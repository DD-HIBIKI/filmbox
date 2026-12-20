#include "../src/vf_direct.h"
#include <cassert>
#include <cstdio>
#include <cstring>

int main() {
    vfnet::Pair pair;
    assert(!pair.parse(""));
    assert(!pair.parse("wrong-ap 0123456789abcdef0123456789abcdef"));
    assert(!pair.parse("FilmBox-01234567 short"));
    assert(pair.parse("FilmBox-01234567 0123456789abcdef0123456789abcdef"));
    assert(!pair.parse("FilmBox-01234567 0123456789abcdef0123456789abcdefx"));
    assert(!strcmp(pair.ssid, "FilmBox-01234567"));
    assert(!strcmp(pair.psk, "0123456789abcdef0123456789abcdef"));
    assert(!vfnet::retryDue(false, 3000));
    assert(vfnet::retryDue(false, 3300));
    assert(!vfnet::retryDue(true, 7000));
    assert(vfnet::retryDue(true, 8000));
    std::puts("vf_direct_test PASSED");
    return 0;
}
