/// Index unit tests — core correctness of search, insert, remove, upsert.
#include "index.hpp"
#include <cassert>
#include <chrono>
#include <iostream>
#include <vector>

static int pass = 0, fail = 0;
#define T(cond, msg) do { \
    if (cond) pass++; else { std::cerr << "FAIL " << msg << "\n"; fail++; } \
} while(0)
#define EQ(a,b,msg) T((a)==(b), msg << " (" << a << " vs " << b << ")")

static ff::FileEntry E(const std::string& n, const std::string& p, uintmax_t s=0, time_t m=0) {
    return ff::FileEntry(n, p, s, m);
}

void t_prefix() {
    ff::Index idx; idx.build({E("abc","/abc"), E("abd","/abd"), E("xyz","/xyz")});
    EQ(idx.search_prefix("ab").size(), 2, "prefix ab → 2");
    EQ(idx.search_prefix("a").size(), 2, "prefix a → 2");
    EQ(idx.search_prefix("zz").size(), 0, "prefix zz → 0");
}

void t_substr() {
    ff::Index idx; idx.build({E("main.cpp","/home/main.cpp"), E("test.py","/home/test.py")});
    EQ(idx.search_substr("cpp").size(), 1, "substr cpp → 1");
    EQ(idx.search_substr(".py").size(), 1, "substr .py → 1");
    // fullpath matching removed — should NOT match by path
    EQ(idx.search_substr("home").size(), 0, "substr home → 0 (filename only)");
}

void t_multi_kw() {
    ff::Index idx; idx.build({E("main.cpp","/a"), E("main.py","/b"), E("test.cpp","/c")});
    EQ(idx.search("main cpp").size(), 1, "AND main+cpp → 1");
    T(idx.search("main cpp")[0].filename == "main.cpp", "AND result correct");
}

void t_insert_remove() {
    ff::Index idx; idx.build({E("a","/a"), E("c","/c")});
    idx.insert(E("b","/b")); EQ(idx.size(), 3, "insert → 3");
    idx.remove("/b");       EQ(idx.size(), 2, "remove → 2");
    idx.remove("/nonexist"); EQ(idx.size(), 2, "remove nonexistent no-op");
}

void t_upsert() {
    ff::Index idx; idx.build({E("a","/a",100,1)});
    idx.insert(E("a","/a",200,2));
    EQ(idx.size(), 1, "upsert size 1");
    EQ(idx.search_substr("a")[0].size, 200, "upsert size updated");
}

void t_case_insensitive() {
    ff::Index idx; idx.build({E("Main.cpp","/a"), E("MAIN.h","/b")});
    EQ(idx.search("main").size(), 2, "case-insensitive");
}

void t_perf() {
    std::vector<ff::FileEntry> v;
    for (int i=0; i<100000; i++) v.push_back(E("f"+std::to_string(i)+".cpp","/d/f"+std::to_string(i)+".cpp"));
    ff::Index idx;
    auto t0 = std::chrono::steady_clock::now();
    idx.build(std::move(v));
    auto ms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t0).count();
    std::cout << "  build 100k: " << ms << "ms\n"; T(ms < 500, "build < 500ms");

    auto t1 = std::chrono::steady_clock::now();
    idx.search_prefix("f500");
    auto pms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t1).count();
    std::cout << "  prefix: " << pms << "ms\n"; T(pms < 5, "prefix < 5ms");

    auto t2 = std::chrono::steady_clock::now();
    idx.search_substr("cpp");
    auto sms = std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t2).count();
    std::cout << "  substr: " << sms << "ms\n"; T(sms < 30, "substr < 30ms");
}

int main() {
    std::cout << "=== Index tests ===\n";
    t_prefix(); t_substr(); t_multi_kw(); t_insert_remove();
    t_upsert(); t_case_insensitive(); t_perf();
    std::cout << pass+fail << " checks, " << pass << " passed, " << fail << " failed\n";
    return fail ? 1 : 0;
}
