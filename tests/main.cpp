#include "check.hpp"

// usage: gitforge_tests [name filter] [shard] [shard count]
int main(int argc, char** argv) {
    const std::string filter = argc > 1 ? argv[1] : "";
    const int shard = argc > 3 ? std::stoi(argv[2]) : 0;
    const int shards = argc > 3 ? std::stoi(argv[3]) : 1;
    int ran = 0, bad = 0, index = 0;
    for (auto& c : t::cases()) {
        if (c.name.find(filter) == std::string::npos) continue;
        if (index++ % shards != shard) continue;
        int before = t::failures;
        std::cout << "[ .... ] " << c.name << std::endl;
        try {
            c.fn();
        } catch (const std::exception& e) {
            t::fail("exception", 0, e.what());
        }
        ++ran;
        if (t::failures != before) { ++bad; std::cout << "[ FAIL ] " << c.name << "\n"; }
    }
    std::cout << ran - bad << " of " << ran << " tests passed\n";
    return bad == 0 && ran > 0 ? 0 : 1;
}
