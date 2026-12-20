// Tests for the launcher's "this computer's addresses" logic (src/setup/local_addrs.h).
#include <cstdio>

#include "setup/local_addrs.h"

using namespace bots::setup;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static uint32_t Ip(uint32_t a, uint32_t b, uint32_t c, uint32_t d) { return a << 24 | b << 16 | c << 8 | d; }

int main() {
  CHECK(IsListableAddress(Ip(192, 168, 1, 5)));
  CHECK(IsListableAddress(Ip(10, 0, 0, 2)));
  CHECK(IsListableAddress(Ip(100, 64, 0, 2)));  // /32 style addresses are listed
  CHECK(!IsListableAddress(0));
  CHECK(!IsListableAddress(Ip(127, 0, 0, 1)));
  CHECK(!IsListableAddress(Ip(169, 254, 250, 1)));
  CHECK(IsListableAddress(Ip(169, 253, 1, 1)));
  CHECK(!IsListableAddress(Ip(224, 0, 0, 251)));
  CHECK(!IsListableAddress(Ip(255, 255, 255, 255)));

  CHECK(DottedAddress(Ip(26, 14, 2, 3)) == "26.14.2.3");
  CHECK(std::string(VpnGuess(Ip(26, 1, 2, 3))) == "Radmin");
  CHECK(std::string(VpnGuess(Ip(25, 1, 2, 3))) == "Hamachi");
  CHECK(std::string(VpnGuess(Ip(100, 64, 0, 1))) == "Tailscale");
  CHECK(std::string(VpnGuess(Ip(100, 127, 255, 1))) == "Tailscale");
  CHECK(std::string(VpnGuess(Ip(100, 63, 255, 1))).empty());
  CHECK(std::string(VpnGuess(Ip(100, 128, 0, 1))).empty());
  CHECK(std::string(VpnGuess(Ip(192, 168, 1, 5))).empty());

  const auto d = DescribeAddresses({Ip(127, 0, 0, 1), Ip(192, 168, 1, 5), Ip(26, 14, 2, 3), Ip(192, 168, 1, 5), Ip(169, 254, 1, 1),
                                    Ip(100, 100, 1, 2)});
  CHECK(d.size() == 3);
  CHECK(d.size() == 3 && d[0] == "192.168.1.5");
  CHECK(d.size() == 3 && d[1] == "26.14.2.3 (may be Radmin)");
  CHECK(d.size() == 3 && d[2] == "100.100.1.2 (may be Tailscale)");
  CHECK(DescribeAddresses({}).empty());
  CHECK(YourAddressesHeading({}).empty());
  CHECK(!YourAddressesHeading({"192.168.1.5"}).empty());

  if (failures == 0) std::printf("local_addrs_test: ok\n");
  return failures ? 1 : 0;
}
