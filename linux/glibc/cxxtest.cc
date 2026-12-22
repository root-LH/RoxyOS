#include <algorithm>
#include <condition_variable>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

/* libstdc++ and libgcc_s: exceptions (unwinding through shared objects), threads, streams. */

static int failures;

static void check(const std::string &what, bool ok)
{
    std::cout << what << std::string(what.size() < 56 ? 56 - what.size() : 0, ' ') << (ok ? " ok" : " FAIL") << std::endl;
    failures += !ok;
}

struct Counter
{
    static int alive;

    Counter() { alive++; }
    ~Counter() { alive--; }
};

int Counter::alive;

static void thrower(int depth)
{
    Counter c;

    if (depth == 0)
        throw std::runtime_error("from below");

    thrower(depth - 1);
}

int main()
{
    std::string what;

    try
    {
        thrower(10);
    }
    catch (const std::exception &e)
    {
        what = e.what();
    }

    check("an exception through 10 frames", what == "from below" && Counter::alive == 0);

    try
    {
        std::map<int, int>().at(5);
    }
    catch (const std::out_of_range &)
    {
        what = "range";
    }

    check("one thrown inside libstdc++", what == "range");

    std::mutex lock;
    std::condition_variable changed;
    std::vector<int> done;
    std::vector<std::thread> threads;

    for (int i = 0; i < 4; i++)
        threads.emplace_back([&, i] {
            std::lock_guard<std::mutex> guard(lock);

            done.push_back(i);
            changed.notify_one();
        });

    {
        std::unique_lock<std::mutex> guard(lock);

        changed.wait(guard, [&] { return done.size() == 4; });
    }

    for (auto &t : threads)
        t.join();

    std::sort(done.begin(), done.end());
    check("std::thread, condition_variable", done == std::vector<int>({ 0, 1, 2, 3 }));

    std::ofstream("/tmp/cxx") << "pi " << 3.25 << "\n";

    std::ifstream in("/tmp/cxx");
    std::string word;
    double value = 0;

    in >> word >> value;
    check("fstream", word == "pi" && value == 3.25);
    std::remove("/tmp/cxx");

    std::cout << failures << " failure(s)" << std::endl;

    return failures != 0;
}
