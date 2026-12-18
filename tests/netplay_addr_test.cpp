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

  if (failures) {
    std::printf("%d failures\n", failures);
    return 1;
  }
  std::printf("netplay_addr_test: ok\n");
  return 0;
}
