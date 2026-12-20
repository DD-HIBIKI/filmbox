// Portable host test for FilmBox LIVE mDNS reply parser (plus optional LAN probe on POSIX).
#include "../src/vf_protocol.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

static void appendU16(std::vector<uint8_t> &buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v >> 8));
    buf.push_back(static_cast<uint8_t>(v & 0xFF));
}

static void appendName(std::vector<uint8_t> &buf, const char *wire) {
    const size_t n = strlen(wire) + 1;
    buf.insert(buf.end(), wire, wire + n);
}

static std::vector<uint8_t> buildReply(uint16_t port, const char *txt1, const char *txt2, const char *txt3) {
    static const char inst[] = "\x07" "filmbox\x08_filmbox\x04_tcp\x05local";
    std::vector<uint8_t> pkt;
    // Header: id=0, flags=0x8400 (response), qd=0, an=2, ns=0, ar=0
    appendU16(pkt, 0);
    appendU16(pkt, 0x8400);
    appendU16(pkt, 0);
    appendU16(pkt, 2);
    appendU16(pkt, 0);
    appendU16(pkt, 0);

    // Answer 1: SRV (type 33)
    appendName(pkt, inst);
    appendU16(pkt, 33);
    appendU16(pkt, 1);
    appendU16(pkt, 0); appendU16(pkt, 5); // TTL
    appendU16(pkt, 7);                    // RDLENGTH (6 bytes + 1 root label)
    appendU16(pkt, 0); appendU16(pkt, 0); appendU16(pkt, port);
    pkt.push_back(0);

    // Answer 2: TXT (type 16)
    std::vector<uint8_t> txt;
    for (const char *s : {txt1, txt2, txt3}) {
        if (!s) continue;
        const size_t len = strlen(s);
        txt.push_back(static_cast<uint8_t>(len));
        txt.insert(txt.end(), s, s + len);
    }
    appendName(pkt, inst);
    appendU16(pkt, 16);
    appendU16(pkt, 1);
    appendU16(pkt, 0); appendU16(pkt, 5);
    appendU16(pkt, static_cast<uint16_t>(txt.size()));
    pkt.insert(pkt.end(), txt.begin(), txt.end());
    return pkt;
}

int main() {
    using namespace vfproto;
    assert(offset(3.0f) == 3.0f);
    assert(offset(-70.0f) == -30.0f && offset(48.0f) == 30.0f);

    Endpoint ep;
    assert(!parseReply(reinterpret_cast<const uint8_t *>(query), sizeof(query) - 1, "127.0.0.1", ep));

    auto valid = buildReply(8765, "vf=2", "live=1", "key=AbCdEfGhIjKlMnOpQrStUvWx");
    assert(parseReply(valid.data(), valid.size(), "192.168.1.6", ep));
    assert(!strcmp(ep.host, "192.168.1.6") && ep.port == 8765);
    assert(!strcmp(ep.key, "AbCdEfGhIjKlMnOpQrStUvWx"));

    ep = {};
    auto notLive = buildReply(8765, "vf=2", "live=0", "key=AbCdEfGhIjKlMnOpQrStUvWx");
    assert(!parseReply(notLive.data(), notLive.size(), "192.168.1.6", ep));

    auto oldVer = buildReply(8765, "vf=1", "live=1", "key=AbCdEfGhIjKlMnOpQrStUvWx");
    assert(!parseReply(oldVer.data(), oldVer.size(), "192.168.1.6", ep));

    auto badKey = buildReply(8765, "vf=2", "live=1", "key=too_short");
    assert(!parseReply(badKey.data(), badKey.size(), "192.168.1.6", ep));

#ifndef _WIN32
    int polls = 0;
    assert(!discover(ep, 0, [&] { ++polls; return false; }));
    assert(polls == 1);
#endif

    std::puts("vf_protocol_test PASSED");
    return 0;
}
