#include "broker.hpp"

#include <charconv>
#include <chrono>
#include <map>
#include <thread>
#include <unordered_set>

namespace {

// Детерминированный хэш FNV-1a: одна и та же категория всегда даёт один и тот же
// номер партиции на любом Map-воркере и на любом узле, состояние между вызовами не копим.
std::uint64_t fnv1a(const std::string& s) noexcept {
    std::uint64_t h = 1469598103934665603ull;
    for (char c : s) {
        h ^= static_cast<std::uint8_t>(c);
        h *= 1099511628211ull;
    }
    return h;
}

// Пустая строка или строка из одних пробельных символов.
bool blank(const std::string& s) noexcept {
    return s.find_first_not_of(" \t\r\n") == std::string::npos;
}

// Проверка на целое неотрицательное число
bool amount(const std::string& s, std::int64_t& out) noexcept {
    if (s.empty()) return false;
    for (char c : s)
        if (c < '0' || c > '9') return false;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc{} && end == s.data() + s.size();
}

}  // namespace

int partition(const std::string& category, int partitions) {
    return static_cast<int>(fnv1a(category) % static_cast<std::uint64_t>(partitions));
}

void map(const Chunk& chunk, int partitions, int level, Broker& broker) {
    // Комбинер (level >= 2): локальная сумма категория -> копейки на время одной пачки.
    std::map<std::string, std::int64_t> local;

    for (const std::string& raw : chunk.rows) {
        auto f = split(raw, ',');
        // Ровно 4 поля, непустые order_id и category.
        if (f.size() != 4 || blank(f[0]) || blank(f[1])) {
            broker.dlq(raw);
            continue;
        }
        std::int64_t value;
        if (!amount(f[2], value)) {
            broker.dlq(raw);
            continue;
        }
        const bool paid = f[3] == "PAID";
        if (!paid && f[3] != "PENDING" && f[3] != "CANCELLED") {
            broker.dlq(raw);
            continue;
        }
        // PENDING/CANCELLED — корректные данные: просто не входят в выручку, в DLQ их не кладём.
        if (!paid) continue;

        if (level == 1) {
            // Уровень 1: по одному append на каждый оплаченный заказ (без Combiner).
            // Ключ строим из постоянного chunk.id и order_id, а не из chunk.tag:
            // при повторной выдаче пачки tag меняется, а ключ обязан остаться прежним,
            // чтобы Reduce мог отсечь дубликат.
            broker.append(partition(f[1], partitions), chunk.id + ":" + f[0], f[1], value);
        } else {
            local[f[1]] += value;
        }
    }

    if (level >= 2) {
        // Не более одного append на категорию, присутствующую в пачке (максимум 8 вместо 300+).
        for (const auto& [cat, sum] : local)
            broker.append(partition(cat, partitions), chunk.id + ":" + cat, cat, sum);
    }

    // Строго после всех append и dlq этой пачки.
    broker.ack(chunk.tag);
}

void reduce(int partition, [[maybe_unused]] int level, Broker& broker) {
    std::map<std::string, std::int64_t> sums;     // категория -> выручка этой партиции
    std::unordered_set<std::string> seen;         // учтённые ключи: защита от дублей при level 4
    int offset = broker.offset(partition);

    while (true) {
        Batch batch = broker.read(partition, offset, 64);
        if (batch.state == State::END) break;  // все пачки подтверждены, партиция дочитана
        if (batch.state == State::WAIT) {      // Map-воркеры ещё работают
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        for (const Record& rec : batch.records) {
            offset = rec.offset + 1;
            // Повторная доставка пачки (level 4) кладёт в журнал дубли с теми же ключами:
            // их не прибавляем, но офсет продвигаем, чтобы чтение не встало.
            if (seen.insert(rec.key).second) sums[rec.category] += rec.value;
        }
        broker.commit(partition, offset);
    }

    for (const auto& [cat, total] : sums) broker.result(partition, cat, total);
}