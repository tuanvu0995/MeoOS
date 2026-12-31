// C++ of x86-64's glibc: exceptions (the unwinder finds its tables through the program headers), also in a thread.
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

struct Count {
    int *n;
    ~Count() { ++*n; }
};

static void deeper(int depth, int *unwound)
{
    Count c{unwound};
    if (!depth) throw std::runtime_error("thrown " + std::to_string(*unwound));
    deeper(depth - 1, unwound);
}

static bool round_trip()
{
    int unwound = 0;
    try {
        deeper(10, &unwound);
    } catch (const std::exception &e) {
        return unwound == 11 && std::string(e.what()) == "thrown 0";
    }
    return false;
}

int main()
{
    bool ok = round_trip();
    std::vector<std::thread> threads;
    bool each[4] = {};
    for (int i = 0; i < 4; i++) threads.emplace_back([&each, i] { each[i] = round_trip(); });
    for (auto &t : threads) t.join();
    for (bool one : each) ok = ok && one;
    std::printf("cxx: %s\n", ok ? "ok" : "FAILED");
    return ok ? 0 : 1;
}
