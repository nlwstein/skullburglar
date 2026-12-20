// Plain-assert tests for the SDK's include/rex/system/netplay_addr.h (SDK patch 0018): the Join by address list, address
// parsing, and the advertised-address correction. Built against the patched SDK's headers, as the audio tests are:
//   c++ -std=c++20 -Wall -Werror -I <patched sdk>/include tests/netplay_addr_test.cpp -o /tmp/t && /tmp/t
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <rex/system/netplay_addr.h>

using namespace rex::system::netplay_addr;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static bool Same(const std::vector<std::string>& a, std::initializer_list<const char*> b) {
  if (a.size() != b.size()) return false;
  size_t i = 0;
  for (const char* s : b) if (a[i++] != s) return false;
  return true;
}

int main() {
  // The list: separators, empties, repeats, ports, schemes.
  CHECK(Same(SplitHostList(""), {}));
  CHECK(Same(SplitHostList("  ,; \n"), {}));
  CHECK(Same(SplitHostList("10.0.0.2"), {"10.0.0.2"}));
  CHECK(Same(SplitHostList("10.0.0.2, buddy.example;10.0.0.3"), {"10.0.0.2", "buddy.example", "10.0.0.3"}));
  CHECK(Same(SplitHostList("a.b a.b A.B"), {"a.b"}));
  CHECK(Same(SplitHostList("10.0.0.2:8000"), {"10.0.0.2"}));
  CHECK(Same(SplitHostList("http://host.example/"), {"host.example"}));
  CHECK(Same(SplitHostList("host.example."), {"host.example"}));
  CHECK(Same(SplitHostList("a\nb\r\nc"), {"a", "b", "c"}));
  CHECK(SplitHostList("1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18", 16).size() == 16);
  CHECK(Same(SplitHostList("host:abc"), {"host:abc"}));  // not a port: left for the parser to refuse

  // Addresses.
  uint32_t ip = 0;
  CHECK(ParseIpv4("10.1.2.3", &ip) && ip == 0x0A010203);
  CHECK(ParseIpv4("26.255.0.1", &ip) && ip == 0x1AFF0001);
  CHECK(ParseIpv4("100.64.0.9", &ip) && ip == 0x64400009);
  CHECK(ParseIpv4("0.1.2.3", &ip));
  CHECK(!ParseIpv4("", &ip));
  CHECK(!ParseIpv4("10.1.2", &ip));
  CHECK(!ParseIpv4("10.1.2.3.4", &ip));
  CHECK(!ParseIpv4("10.1.2.256", &ip));
  CHECK(!ParseIpv4("10.1.2.03", &ip));  // leading zero
  CHECK(!ParseIpv4("10.1.2.3 ", &ip));
  CHECK(!ParseIpv4(" 10.1.2.3", &ip));
  CHECK(!ParseIpv4("10..2.3", &ip));
  CHECK(!ParseIpv4("a.b.c.d", &ip));
  CHECK(!ParseIpv4("0.0.0.0", &ip));
  CHECK(!ParseIpv4("255.255.255.255", &ip));
  CHECK(!ParseIpv4("224.0.0.1", &ip));
  CHECK(!ParseIpv4("1111.2.3.4", &ip));
  CHECK(!ParseIpv4("10.1.2.3", nullptr) == false);  // a null out pointer is fine

  // Names.
  CHECK(IsHostName("buddy"));
  CHECK(IsHostName("buddy.example.com"));
  CHECK(IsHostName("my-pc.local"));
  CHECK(IsHostName("DESKTOP-ABC123"));
  CHECK(IsHostName("pc1"));
  CHECK(!IsHostName(""));
  CHECK(!IsHostName("10.1.2"));        // a mistyped address, not a name
  CHECK(!IsHostName("10.1.2.3.4"));
  CHECK(!IsHostName("-bad"));
  CHECK(!IsHostName("bad-"));
  CHECK(!IsHostName("a..b"));
  CHECK(!IsHostName(".a"));
  CHECK(!IsHostName("a b"));
  CHECK(!IsHostName("under_score"));
  CHECK(!IsHostName(std::string(64, 'a')));
  CHECK(IsHostName(std::string(63, 'a')));

  // The advertised address.
  auto make = [](uint32_t ip, uint32_t slot, uint8_t* x) {  // the netplay layer's BuildXnAddr
    std::memset(x, 0, kXnAddrSize);
    const uint8_t be[4] = {uint8_t(ip >> 24), uint8_t(ip >> 16), uint8_t(ip >> 8), uint8_t(ip)};
    std::memcpy(x + 0, be, 4);
    x[9] = uint8_t(slot);
    x[10] = 0x02;
    x[11] = uint8_t(0x50 | slot);
    std::memcpy(x + 12, be, 4);
    std::memcpy(x + 16, "RXNP", 4);
    x[20] = uint8_t(slot);
  };
  std::vector<uint8_t> pkt(80, 0xAB);
  make(0xC0A80105, 0, pkt.data() + 21);  // 192.168.1.5 at an odd offset
  CHECK(FindXnAddr(pkt.data(), pkt.size(), 0) == 21);
  CHECK(FindXnAddr(pkt.data(), pkt.size(), 1) == std::string::npos);  // another slot's: not this sender's
  CHECK(RewriteXnAddr(pkt.data(), pkt.size(), 0x1A000007, 0));         // came from 26.0.0.7
  CHECK(pkt[21] == 26 && pkt[24] == 7 && pkt[21 + 12] == 26 && pkt[21 + 15] == 7);
  CHECK(std::memcmp(pkt.data() + 21 + 16, "RXNP", 4) == 0 && pkt[21 + 20] == 0);
  CHECK(!RewriteXnAddr(pkt.data(), pkt.size(), 0x1A000007, 0));        // already right
  // Slot 3, and a source on loopback or zero is never used.
  std::vector<uint8_t> p2(60, 0);
  make(0x0A000009, 3, p2.data() + 4);
  CHECK(!RewriteXnAddr(p2.data(), p2.size(), 0x7F000001, 3));
  CHECK(!RewriteXnAddr(p2.data(), p2.size(), 0, 3));
  CHECK(!RewriteXnAddr(p2.data(), p2.size(), 0x0A000001, 2));  // wrong slot
  CHECK(RewriteXnAddr(p2.data(), p2.size(), 0x0A000001, 3) && p2[4 + 3] == 1);
  // Short and unrelated data.
  uint8_t tiny[10] = {};
  CHECK(!RewriteXnAddr(tiny, sizeof(tiny), 0x0A000001, 0));
  std::vector<uint8_t> junk(200);
  for (size_t i = 0; i < junk.size(); ++i) junk[i] = uint8_t(i * 7);
  CHECK(!RewriteXnAddr(junk.data(), junk.size(), 0x0A000001, 0));
  // A marker with an address that doesn't match its copy is not an XNADDR.
  std::vector<uint8_t> p3(60, 0);
  make(0x0A000009, 0, p3.data());
  p3[13] ^= 1;
  CHECK(!RewriteXnAddr(p3.data(), p3.size(), 0x0A000001, 0));

  // Which networks a search goes out on.
  auto ifc = [](uint32_t ip, uint32_t mask, bool up = true, bool bc = true, bool lo = false) {
    Iface f; f.ip = ip; f.mask = mask; f.up = up; f.broadcast = bc; f.loopback = lo; return f;
  };
  uint32_t b = 0;
  CHECK(DirectedBroadcast(0xC0A80105, 0xFFFFFF00, &b) && b == 0xC0A801FF);
  CHECK(DirectedBroadcast(0x1A010203, 0xFF000000, &b) && b == 0x1AFFFFFF);  // Radmin-style 26.0.0.0/8
  CHECK(DirectedBroadcast(0x0A000105, 0xFFFFFE00, &b) && b == 0x0A0001FF);   // a /23: the mask, not the octet
  CHECK(DirectedBroadcast(0x0A000101, 0xFFFFFFFC, &b) && b == 0x0A000103);   // /30 still has one
  CHECK(!DirectedBroadcast(0x0A000101, 0xFFFFFFFE, &b));                     // /31
  CHECK(!DirectedBroadcast(0x0A000101, 0xFFFFFFFF, &b));                     // /32
  CHECK(!DirectedBroadcast(0x0A000101, 0, &b));
  CHECK(!DirectedBroadcast(0, 0xFFFFFF00, &b));
  CHECK(IsLinkLocal(0xA9FE0101) && !IsLinkLocal(0xA9FD0101) && !IsLinkLocal(0xC0A80101));
  CHECK(IsSearchable(ifc(0xC0A80105, 0xFFFFFF00)));
  CHECK(!IsSearchable(ifc(0xC0A80105, 0xFFFFFF00, false)));              // down
  CHECK(!IsSearchable(ifc(0xC0A80105, 0xFFFFFF00, true, false)));        // point to point
  CHECK(!IsSearchable(ifc(0x7F000001, 0xFF000000, true, true, true)));   // loopback
  CHECK(!IsSearchable(ifc(0x7F000001, 0xFF000000)));
  CHECK(!IsSearchable(ifc(0xA9FE0101, 0xFFFF0000)));                     // link-local
  CHECK(!IsSearchable(ifc(0x64400009, 0xFFFFFFFF)));                     // /32 (WireGuard, Tailscale)
  CHECK(!IsSearchable(ifc(0xE0000001, 0xFF000000)));                     // multicast

  // Home LAN plus Radmin plus a bridge: the primary first, then the others in system order.
  const std::vector<Iface> two = {ifc(0x7F000001, 0xFF000000, true, true, true), ifc(0xC0A80105, 0xFFFFFF00),
                                  ifc(0x1A010203, 0xFF000000), ifc(0xAC110001, 0xFFFF0000, false)};
  SearchSet set = BuildSearchSet(two, 0xC0A801FF, {0xC0A80105});
  CHECK(set.broadcasts == (std::vector<uint32_t>{0xC0A801FF, 0x1AFFFFFF}));
  CHECK(set.addresses == (std::vector<uint32_t>{0xC0A80105, 0x1A010203}));  // loopback and the down adapter left out
  // A plain LAN gives exactly one broadcast address, as before.
  set = BuildSearchSet({ifc(0xC0A80105, 0xFFFFFF00)}, 0xC0A801FF, {0xC0A80105});
  CHECK(set.broadcasts == (std::vector<uint32_t>{0xC0A801FF}));
  // The same network twice (two addresses on one adapter, or the peer adapter equal to the default): no repeats.
  set = BuildSearchSet({ifc(0xC0A80105, 0xFFFFFF00), ifc(0xC0A80106, 0xFFFFFF00)}, 0xC0A801FF, {0xC0A80105, 0xC0A80105});
  CHECK(set.broadcasts.size() == 1 && set.addresses.size() == 2);
  // No adapters listed: the primary alone (limited broadcast when the game could not tell).
  set = BuildSearchSet({}, 0xFFFFFFFF, {0xC0A80105});
  CHECK(set.broadcasts == (std::vector<uint32_t>{0xFFFFFFFF}) && set.addresses == (std::vector<uint32_t>{0xC0A80105}));
  // Link-local is skipped as an extra, but kept when the game chose it (two computers on one cable).
  const std::vector<Iface> cable = {ifc(0xA9FE0A01, 0xFFFF0000), ifc(0xC0A80105, 0xFFFFFF00)};
  set = BuildSearchSet(cable, 0xC0A801FF, {0xC0A80105});
  CHECK(set.broadcasts == (std::vector<uint32_t>{0xC0A801FF}));
  set = BuildSearchSet(cable, 0xA9FEFFFF, {0xA9FE0A01});
  CHECK(set.broadcasts == (std::vector<uint32_t>{0xA9FEFFFF, 0xC0A801FF}));
  // The cap: twelve virtual adapters give eight addresses, and the primary and the game's chosen ones survive.
  std::vector<Iface> many;
  for (uint32_t i = 0; i < 12; ++i) many.push_back(ifc(0x0A000005 + (i << 16), 0xFFFFFF00));
  many.push_back(ifc(0xC0A80105, 0xFFFFFF00));  // the default route's, listed last
  set = BuildSearchSet(many, 0xC0A801FF, {0xC0A80105});
  CHECK(set.broadcasts.size() == 8 && set.broadcasts[0] == 0xC0A801FF);
  CHECK(set.addresses.size() == 13 && set.addresses[0] == 0xC0A80105);
  set = BuildSearchSet(many, 0xC0A801FF, {0xC0A80105}, 3);
  CHECK(set.broadcasts.size() == 3);
  // The own-address list is capped too, and two equal sets compare equal.
  std::vector<Iface> lots;
  for (uint32_t i = 0; i < 100; ++i) lots.push_back(ifc(0x0A000005 + (i << 16), 0xFFFFFF00));
  CHECK(BuildSearchSet(lots, 0x0A0000FF, {}).addresses.size() == 32);
  CHECK(BuildSearchSet(two, 0xC0A801FF, {0xC0A80105}) == BuildSearchSet(two, 0xC0A801FF, {0xC0A80105}));

  // One answer per host (AnswerDedupe): the copies of an answer are dropped, a new search and a late repeat deliver again.
  {
    const uint8_t a[] = {1, 2, 3, 4, 5, 6, 7, 8};
    uint8_t b[sizeof(a)];
    std::memcpy(b, a, sizeof(a));
    b[7] = 9;
    // The same bytes and sender slot, the same key; any difference in the bytes, the length or the slot changes it.
    CHECK(AnswerKey(a, sizeof(a), 0) == AnswerKey(a, sizeof(a), 0));
    CHECK(AnswerKey(a, sizeof(a), 0) != AnswerKey(b, sizeof(a), 0));
    CHECK(AnswerKey(a, sizeof(a), 0) != AnswerKey(a, sizeof(a) - 1, 0));
    CHECK(AnswerKey(a, sizeof(a), 0) != AnswerKey(a, sizeof(a), 1));
    AnswerDedupe d;
    const uint64_t ka = AnswerKey(a, sizeof(a), 0), kb = AnswerKey(b, sizeof(b), 0);
    // Nine copies of one answer (three searches times three adapters) are one delivery.
    CHECK(!d.IsRepeat(ka, 1000));
    for (int i = 0; i < 8; ++i) CHECK(d.IsRepeat(ka, 1000 + i));
    // A different host (other bytes) is its own row.
    CHECK(!d.IsRepeat(kb, 1010));
    CHECK(d.IsRepeat(kb, 1011));
    CHECK(d.IsRepeat(ka, 1012));
    // The window counts from the delivery, not from the last copy: a repeat a second later is delivered, and starts a new window.
    CHECK(d.IsRepeat(ka, 1999));
    CHECK(!d.IsRepeat(ka, 2000));
    CHECK(d.IsRepeat(ka, 2001));
    // A new search starts over at once, inside the window.
    d.Reset();
    CHECK(!d.IsRepeat(ka, 2002));
    CHECK(!d.IsRepeat(kb, 2002));
    // The table is bounded: more than kMaxKeys hosts evict the oldest, which then delivers again.
    d.Reset();
    for (uint64_t k = 1; k <= AnswerDedupe::kMaxKeys + 1; ++k) CHECK(!d.IsRepeat(k, 5000));
    CHECK(!d.IsRepeat(1, 5001));
    CHECK(d.IsRepeat(AnswerDedupe::kMaxKeys + 1, 5001));
  }

  if (failures) {
    std::printf("%d failures\n", failures);
    return 1;
  }
  std::printf("netplay_addr_test: ok\n");
  return 0;
}
