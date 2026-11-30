#include "aggregator.hpp"
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace
{
    namespace asio = boost::asio;
    using namespace std::chrono_literals;
    using namespace asio::experimental::awaitable_operators;

    struct search_state
    {
        std::shared_ptr<const lab3::search> search;
        std::function<void(lab3::answer)> done;
        std::vector<lab3::price_key> keys;
        std::unordered_map<lab3::price_key, std::size_t> positions;
        std::vector<lab3::price_result> prices;
        lab3::clock::time_point cutoff;
        lab3::clock::time_point queued_at = lab3::clock::now();
        std::size_t left = 0;

        search_state(std::shared_ptr<const lab3::search> s, std::function<void(lab3::answer)> callback, int margin)
            : search(std::move(s)), done(std::move(callback)), cutoff(search->deadline - std::chrono::milliseconds(margin))
        {
            for (const auto &route : search->routes)
                for (const auto &flight : route.flights)
                {
                    auto key = flight.key();
                    if (positions.emplace(key, keys.size()).second) keys.push_back(std::move(key));
                }
            prices.resize(keys.size());
            left = keys.size();
        }

        void answer()
        {
            std::vector<lab3::answer::route_result> results;
            for (const auto &route : search->routes)
            {
                bool missing = false, no_seats = false;
                int sum = 0;
                for (const auto &flight : route.flights)
                {
                    const auto &price = prices[positions.at(flight.key())];
                    if (!price.ok()) missing = true;
                    else if (int p = price.price_of(flight.id); p < 0) no_seats = true;
                    else sum += p;
                }
                results.push_back(no_seats ? lab3::answer::route_result::no_seats() : missing ?
                    lab3::answer::route_result::unpriced() : lab3::answer::route_result::priced(sum));
            }
            done(lab3::answer::of(*search, std::move(results)));
        }
    };

    class blocking_aggregator : public lab3::aggregator
    {
        struct state : search_state
        {
            using search_state::search_state;
            std::mutex mutex;
            std::condition_variable cv;
            std::stop_source stop;
            std::size_t running = 0;
            bool closed = false;
        };
        struct job { std::shared_ptr<state> search; std::size_t key; };

    public:
        explicit blocking_aggregator(lab3::kit &kit) : kit_(kit), guard_(asio::make_work_guard(io_))
        {
            int pool = kit.int_option("pool", 128);
            margin_ = kit.int_option("margin", 15);
            if (pool < 1 || margin_ < 1 || margin_ >= 300) throw std::invalid_argument("invalid pool or margin");
            for (int i = 0; i < pool; i++) workers_.emplace_back([this] { worker(); });
            timer_thread_ = std::thread([this] { io_.run(); });
        }

        ~blocking_aggregator() override
        {
            { std::lock_guard lock(queue_mutex_); stopping_ = true; }
            queue_cv_.notify_all();
            for (auto &thread : workers_) thread.join();
            guard_.reset();
            timer_thread_.join();
            auto mean_ms = [](uint64_t ns, uint64_t n) { return n ? double(ns) / n / 1e6 : 0.0; };
            std::fprintf(stderr, "blocking_metrics calls=%llu mean_get_ms=%.3f mean_queue_ms=%.3f mean_slot_ms=%.3f\n",
                         static_cast<unsigned long long>(calls_.load()), mean_ms(get_ns_, calls_),
                         mean_ms(queue_ns_, jobs_), mean_ms(slot_ns_, attempts_));
        }

        void search(std::shared_ptr<const lab3::search> s, std::function<void(lab3::answer)> done) override
        {
            auto st = std::make_shared<state>(std::move(s), std::move(done), margin_);
            asio::post(io_, [this, st]
            {
                auto timer = std::make_shared<asio::steady_timer>(io_, st->cutoff);
                timer->async_wait([this, st, timer](boost::system::error_code) { finish(st); });
                if (st->keys.empty()) finish(st);
            });
            {
                std::lock_guard lock(queue_mutex_);
                for (std::size_t i = 0; i < st->keys.size(); i++) queue_.push_back({st, i});
            }
            queue_cv_.notify_all();
        }

    private:
        void finish(const std::shared_ptr<state> &st)
        {
            std::unique_lock lock(st->mutex);
            if (st->closed) return;
            st->closed = true;
            lock.unlock();
            st->stop.request_stop();
            slots_cv_.notify_all();
            lock.lock();
            st->cv.wait(lock, [&] { return st->running == 0; });
            lock.unlock();
            st->answer();
        }

        void worker()
        {
            while (true)
            {
                job task;
                {
                    std::unique_lock lock(queue_mutex_);
                    queue_cv_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
                    if (queue_.empty()) return;
                    task = std::move(queue_.front());
                    queue_.pop_front();
                }
                auto st = task.search;
                queue_ns_ += std::chrono::duration_cast<std::chrono::nanoseconds>(lab3::clock::now() - st->queued_at).count();
                jobs_++;
                {
                    std::lock_guard lock(st->mutex);
                    if (st->closed) continue;
                    st->running++;
                }
                const auto &key = st->keys[task.key];
                lab3::price_result price;
                while (lab3::clock::now() < st->cutoff && !st->stop.stop_requested())
                {
                    auto waiting = lab3::clock::now();
                    bool acquired;
                    {
                        std::unique_lock lock(slots_mutex_);
                        acquired = slots_cv_.wait_until(lock, st->stop.get_token(), st->cutoff,
                            [&] { return in_flight_[key.airline] < kit_.limit(key.airline); });
                        acquired = acquired && !st->stop.stop_requested();
                        if (acquired) in_flight_[key.airline]++;
                    }
                    slot_ns_ += std::chrono::duration_cast<std::chrono::nanoseconds>(lab3::clock::now() - waiting).count();
                    attempts_++;
                    if (!acquired) break;
                    auto remaining = st->cutoff - lab3::clock::now();
                    if (remaining > lab3::clock::duration::zero() && !st->stop.stop_requested())
                    {
                        auto begin = lab3::clock::now();
                        price = kit_.client.get(key, st->search->id, remaining, st->stop.get_token());
                        get_ns_ += std::chrono::duration_cast<std::chrono::nanoseconds>(lab3::clock::now() - begin).count();
                        calls_++;
                    }
                    {
                        std::lock_guard lock(slots_mutex_);
                        in_flight_[key.airline]--;
                    }
                    slots_cv_.notify_all();
                    if (price.k != lab3::price_result::kind::err) break;
                }
                bool complete;
                {
                    std::lock_guard lock(st->mutex);
                    st->prices[task.key] = std::move(price);
                    st->running--;
                    complete = --st->left == 0;
                }
                st->cv.notify_all();
                if (complete) asio::post(io_, [this, st] { finish(st); });
            }
        }

        lab3::kit &kit_;
        int margin_;
        asio::io_context io_;
        asio::executor_work_guard<asio::io_context::executor_type> guard_;
        std::thread timer_thread_;
        std::vector<std::thread> workers_;
        std::mutex queue_mutex_, slots_mutex_;
        std::condition_variable queue_cv_;
        std::condition_variable_any slots_cv_;
        std::deque<job> queue_;
        std::map<std::string, int> in_flight_;
        bool stopping_ = false;
        std::atomic<uint64_t> calls_{0}, get_ns_{0}, jobs_{0}, queue_ns_{0}, attempts_{0}, slot_ns_{0};
    };

    class async_aggregator : public lab3::aggregator
    {
        struct airline_state
        {
            int in_flight = 0;
            std::deque<std::shared_ptr<asio::steady_timer>> waiters;
        };
    public:
        explicit async_aggregator(lab3::kit &kit) : kit_(kit), guard_(asio::make_work_guard(io_))
        {
            margin_ = kit.int_option("margin", 15);
            max_requests_ = kit.int_option("max_requests", 768);
            if (margin_ < 1 || margin_ >= 300 || max_requests_ < 1)
                throw std::invalid_argument("invalid margin or max_requests");
            thread_ = std::thread([this] { io_.run(); });
        }

        ~async_aggregator() override
        {
            guard_.reset();
            thread_.join();
            std::fprintf(stderr, "async_metrics max_requests=%d peak_requests=%d mean_admission_ms=%.3f\n",
                         max_requests_, peak_requests_, calls_ ? double(admission_ns_) / calls_ / 1e6 : 0.0);
        }

        void search(std::shared_ptr<const lab3::search> s, std::function<void(lab3::answer)> done) override
        {
            auto st = std::make_shared<search_state>(std::move(s), std::move(done), margin_);
            asio::post(io_, [this, st]
            {
                if (st->keys.empty()) { st->answer(); return; }
                for (std::size_t i = 0; i < st->keys.size(); i++)
                    asio::co_spawn(io_, request(st, i), [st](std::exception_ptr)
                    {
                        if (--st->left == 0) st->answer();
                    });
            });
        }

    private:
        asio::awaitable<void> request(std::shared_ptr<search_state> st, std::size_t i)
        {
            const auto &key = st->keys[i];
            asio::steady_timer timer(io_);
            auto &airline = airlines_[key.airline];
            while (lab3::clock::now() < st->cutoff)
            {
                auto *blocked = airline.in_flight >= kit_.limit(key.airline) ? &airline :
                    total_.in_flight >= max_requests_ ? &total_ : nullptr;
                if (blocked)
                {
                    auto waiter = std::make_shared<asio::steady_timer>(io_, st->cutoff);
                    blocked->waiters.push_back(waiter);
                    boost::system::error_code error;
                    co_await waiter->async_wait(asio::redirect_error(asio::use_awaitable, error));
                    continue;
                }
                airline.in_flight++;
                total_.in_flight++;
                peak_requests_ = std::max(peak_requests_, total_.in_flight);
                admission_ns_ += std::chrono::duration_cast<std::chrono::nanoseconds>(lab3::clock::now() - st->queued_at).count();
                calls_++;
                timer.expires_at(st->cutoff);
                try
                {
                    auto response = co_await (kit_.client.async_get(key, st->search->id) ||
                                             timer.async_wait(asio::use_awaitable));
                    if (response.index() == 0) st->prices[i] = std::move(std::get<0>(response));
                }
                catch (...)
                {
                    release(airline);
                    release(total_);
                    throw;
                }
                release(airline);
                release(total_);
                if (st->prices[i].k != lab3::price_result::kind::err) break;
            }
        }

        void release(airline_state &airline)
        {
            airline.in_flight--;
            while (!airline.waiters.empty())
            {
                auto waiter = std::move(airline.waiters.front());
                airline.waiters.pop_front();
                if (waiter->expiry() <= lab3::clock::now()) continue;
                if (waiter->cancel() != 0) break;
            }
        }

        lab3::kit &kit_;
        int margin_;
        int max_requests_, peak_requests_ = 0;
        uint64_t calls_ = 0, admission_ns_ = 0;
        airline_state total_;
        asio::io_context io_;
        asio::executor_work_guard<asio::io_context::executor_type> guard_;
        std::thread thread_;
        std::map<std::string, airline_state> airlines_;
    };

    LAB3_REGISTER("blocking", blocking_aggregator);
    LAB3_REGISTER("async", async_aggregator);
    LAB3_REGISTER("student", async_aggregator);
}
