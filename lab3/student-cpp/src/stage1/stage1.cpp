#include "schedule.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <vector>

#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/global_control.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/task_arena.h>

namespace lab3::stage1
{
    struct flight
    {
        int id, from, to, dep, arr, price;
    };

    struct route
    {
        int price = 0, duration = 0, size = 0;
        std::array<int32_t, 3> flight_ids{};

        bool operator<(const route &other) const
        {
            if (price != other.price) return price < other.price;
            if (duration != other.duration) return duration < other.duration;
            return std::lexicographical_compare(flight_ids.begin(), flight_ids.begin() + size,
                                               other.flight_ids.begin(), other.flight_ids.begin() + other.size);
        }
    };

    struct alignas(64) result
    {
        uint64_t count = 0, examined = 0;
        std::vector<route> top;

        void insert(const route &r)
        {
            if (top.size() == 10 && !(r < top.back())) return;
            top.insert(std::lower_bound(top.begin(), top.end(), r), r);
            if (top.size() > 10) top.pop_back();
        }

        void record(const flight &first, const flight &last, int price, int second = -1)
        {
            count++;
            if (top.size() == 10 && price > top.back().price) return;
            route r;
            r.price = price;
            r.duration = last.arr - first.dep;
            r.flight_ids[0] = first.id;
            r.size = first.id == last.id ? 1 : second < 0 ? 2 : 3;
            if (r.size == 2) r.flight_ids[1] = last.id;
            if (r.size == 3) { r.flight_ids[1] = second; r.flight_ids[2] = last.id; }
            insert(r);
        }

        void merge(const result &other)
        {
            count += other.count;
            examined += other.examined;
            for (const auto &r : other.top) insert(r);
        }
    };

    class index
    {
    public:
        explicit index(const schedule &s) : to_map(s.n_airports), n(s.n_airports),
                                            pair_sizes(n * n), connection_scores(n * n)
        {
            std::unordered_map<std::string, int> ids;
            for (int i = 0; i < n; i++) ids.emplace(s.airport_code(i), i);
            for (int i = 0; i < s.n_flights; i++)
            {
                auto f = s.get(i);
                flight item{f.id, ids.at(f.from), ids.at(f.to), f.dep, f.arr, f.base_price};
                to_map[item.from].push_back(item);
                from_to_map[pair_key(item.from, item.to)].push_back(item);
                pair_sizes[item.from * n + item.to]++;
            }
            auto by_dep = [](const flight &a, const flight &b) { return a.dep < b.dep; };
            for (auto &flights : to_map) std::sort(flights.begin(), flights.end(), by_dep);
            for (auto &[key, flights] : from_to_map) std::sort(flights.begin(), flights.end(), by_dep);

            for (int from = 0; from < n; from++)
                for (int via = 0; via < n; via++)
                {
                    double second = pair_sizes[from * n + via] * 301.0 / (8 * 1440);
                    if (second == 0) continue;
                    for (int to = 0; to < n; to++)
                        connection_scores[from * n + to] += second *
                            (1 + pair_sizes[via * n + to] * 301.0 / (8 * 1440));
                }
        }

        std::span<const flight> find_deps_time(int from, int begin, int end, int to = -1) const
        {
            const std::vector<flight> *flights = &to_map[from];
            if (to >= 0)
            {
                auto it = from_to_map.find(pair_key(from, to));
                if (it == from_to_map.end()) return {};
                flights = &it->second;
            }
            auto lo = std::lower_bound(flights->begin(), flights->end(), begin,
                                      [](const flight &f, int time) { return f.dep < time; });
            auto hi = std::upper_bound(lo, flights->end(), end,
                                      [](int time, const flight &f) { return time < f.dep; });
            return {lo, hi};
        }

        std::span<const flight> find_deps_for_day(int from, int day) const
        {
            return find_deps_time(from, day * 1440, (day + 1) * 1440 - 1);
        }

        double complexity(int from, int to) const { return 1 + connection_scores[from * n + to]; }

    private:
        static uint64_t pair_key(int from, int to)
        {
            return (uint64_t(uint32_t(from)) << 32) | uint32_t(to);
        }
        std::vector<std::vector<flight>> to_map;
        std::unordered_map<uint64_t, std::vector<flight>> from_to_map;
        int n;
        std::vector<uint64_t> pair_sizes;
        std::vector<double> connection_scores;
    };

    void complete_chain(const index &idx, const flight &first, int from, int to, result &res)
    {
        res.examined++;
        if (first.to == from) return;
        if (first.to == to) { res.record(first, first, first.price); return; }
        for (const auto &second : idx.find_deps_time(first.to, first.arr + 60, first.arr + 360))
        {
            res.examined++;
            if (second.to == from || second.to == first.to) continue;
            int price = first.price + second.price;
            if (second.to == to) { res.record(first, second, price); continue; }
            for (const auto &third : idx.find_deps_time(second.to, second.arr + 60, second.arr + 360, to))
            {
                res.examined++;
                res.record(first, third, price + third.price, second.id);
            }
        }
    }

    struct task { std::vector<flight> flights; double cost = 0; };

    class SerialSolutionStrategy
    {
    public:
        result solve(const index &idx, int from, int to, int day) const
        {
            result res;
            for (const auto &first : idx.find_deps_for_day(from, day)) complete_chain(idx, first, from, to, res);
            return res;
        }
    };

    result solve(const index &idx, int from, int to, int day, const std::string &impl,
                 int threads, int threshold, std::vector<uint64_t> &work)
    {
        if (from == to) { work.assign(threads, 0); return {}; }
        if (impl == "serial")
        {
            auto res = SerialSolutionStrategy{}.solve(idx, from, to, day);
            work = {res.examined};
            return res;
        }
        std::vector<task> tasks;
        auto deps = idx.find_deps_for_day(from, day);
        if (impl == "naive" || impl == "split" || impl == "cost")
        {
            std::map<int, std::vector<flight>> airports;
            for (const auto &f : deps) airports[f.to].push_back(f);
            for (const auto &[airport, flights] : airports)
            {
                double cost = impl == "cost" && airport != from && airport != to ? idx.complexity(airport, to) : 1;
                std::size_t chunk = impl == "naive" ? flights.size() :
                    std::max<std::size_t>(1, std::size_t(threshold / cost));
                for (std::size_t i = 0; i < flights.size(); i += chunk)
                {
                    auto end = std::min(flights.size(), i + chunk);
                    tasks.push_back({{flights.begin() + i, flights.begin() + end}, cost * (end - i)});
                }
            }
            if (impl == "cost")
                std::stable_sort(tasks.begin(), tasks.end(), [](const task &a, const task &b) { return a.cost > b.cost; });
        }
        else if (impl != "tbb") throw std::invalid_argument("unknown implementation: " + impl);

        result res;
        work.assign(threads, 0);
        if (impl == "tbb")
        {
            std::vector<result> locals(threads);
            oneapi::tbb::global_control limit(oneapi::tbb::global_control::max_allowed_parallelism, threads);
            oneapi::tbb::task_arena arena(threads);
            arena.execute([&]
            {
                oneapi::tbb::parallel_for(oneapi::tbb::blocked_range<std::size_t>(0, deps.size(), threshold),
                    [&](const auto &range)
                    {
                        auto &local = locals.at(oneapi::tbb::this_task_arena::current_thread_index());
                        for (auto i = range.begin(); i != range.end(); i++) complete_chain(idx, deps[i], from, to, local);
                    });
            });
            int i = 0;
            for (const auto &local : locals) { work.at(i++) = local.examined; res.merge(local); }
        }
        else
        {
            std::atomic<std::size_t> next{0};
            std::vector<result> locals(threads);
            std::vector<std::thread> pool;
            for (int i = 0; i < threads; i++) pool.emplace_back([&, i]
            {
                for (auto t = next.fetch_add(1, std::memory_order_relaxed); t < tasks.size();
                     t = next.fetch_add(1, std::memory_order_relaxed))
                    for (const auto &f : tasks[t].flights) complete_chain(idx, f, from, to, locals[i]);
            });
            for (auto &thread : pool) thread.join();
            for (int i = 0; i < threads; i++) { work[i] = locals[i].examined; res.merge(locals[i]); }
        }
        return res;
    }
}

int main(int argc, char **argv)
{
    try
    {
        std::map<std::string, std::string> args{{"--data", "../data"}, {"--impl", "serial"},
            {"--threads", "1"}, {"--threshold", "16"}, {"--repeat", "1"}, {"--warmup", "0"}, {"--query", "0"}};
        for (int i = 1; i < argc; i += 2)
        {
            if (i + 1 == argc || !args.contains(argv[i])) throw std::invalid_argument("bad argument");
            args[argv[i]] = argv[i + 1];
        }
        int threads = std::stoi(args["--threads"]), threshold = std::stoi(args["--threshold"]);
        int repeat = std::stoi(args["--repeat"]), warmup = std::stoi(args["--warmup"]);
        if (threads < 1 || threshold < 1 || repeat < 1 || warmup < 0)
            throw std::invalid_argument("invalid numeric option");
        std::set<int> queries;
        std::stringstream list(args["--query"]);
        for (std::string q; std::getline(list, q, ',');)
        {
            int query = std::stoi(q);
            if (query < 0) throw std::invalid_argument("invalid query number");
            queries.insert(query);
        }
        if (queries.empty()) throw std::invalid_argument("empty query list");
        auto t0 = std::chrono::steady_clock::now();
        auto sched = lab3::schedule::open(args["--data"] + "/schedule.bin");
        lab3::stage1::index idx(sched);
        std::cerr << "index_ms=" << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() << '\n';
        std::unordered_map<std::string, int> ids;
        for (int i = 0; i < sched.n_airports; i++) ids.emplace(sched.airport_code(i), i);
        std::ifstream in(args["--data"] + "/queries.txt");
        if (!in) throw std::runtime_error("cannot open queries.txt");
        std::string from, to;
        int day, q = 0;
        while (in >> from >> to >> day)
        {
            ++q;
            if (!queries.contains(q) && !queries.contains(0)) continue;
            if (day < 0 || day > 6) throw std::invalid_argument("invalid query day");
            for (int r = -warmup; r < repeat; r++)
            {
                std::vector<uint64_t> work;
                auto begin = std::chrono::steady_clock::now();
                auto res = lab3::stage1::solve(idx, ids.at(from), ids.at(to), day, args["--impl"], threads, threshold, work);
                double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
                if (r < 0) continue;
                std::cout << "Q" << q << ' ' << from << ' ' << to << ' ' << day << " count=" << res.count << " ms=" << ms << '\n';
                for (const auto &route : res.top)
                {
                    std::cout << "  " << route.price << ' ' << route.duration << ' ';
                    for (int i = 0; i < route.size; i++) std::cout << (i ? "-" : "") << route.flight_ids[i];
                    std::cout << '\n';
                }
                std::cerr << "sample," << q << ',' << r << ',' << ms;
                for (auto w : work) std::cerr << ',' << w;
                std::cerr << '\n';
            }
        }
        if (!queries.contains(0) && *queries.rbegin() > q) throw std::invalid_argument("query number exceeds input size");
    }
    catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
}
