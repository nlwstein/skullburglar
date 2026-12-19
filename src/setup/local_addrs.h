// This computer's IPv4 addresses, for the launcher's Co-op page ("Join by address"): a host reads one out to a friend,
// who types it into their own Join by address box. The same set the game's every-adapter search uses: adapter is up, not
// loopback, not link-local (169.254/16). Unlike the search, a /32 adapter (Tailscale, WireGuard) is listed: those are exactly
// the ones that need an address typed. Pure logic here (tests/local_addrs_test.cpp); Enumerate() is in local_addrs.cpp.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace bots::setup {

// Addresses are host byte order: 192.168.1.5 is 0xC0A80105.
inline bool IsListableAddress(uint32_t ip) {
  const uint32_t a = ip >> 24, b = (ip >> 16) & 0xFF;
  if (ip == 0) return false;                  // unspecified
  if (a == 127) return false;                 // loopback
  if (a == 169 && b == 254) return false;     // link-local
  if (a >= 224) return false;                 // multicast, reserved, broadcast
  return true;
}

inline std::string DottedAddress(uint32_t ip) {
  return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 0xFF) + "." + std::to_string((ip >> 8) & 0xFF) + "." +
         std::to_string(ip & 0xFF);
}

// A guess at what kind of network an address belongs to, by its range alone: "" for an ordinary one. The ranges overlap
// with other networks (a company may use 25.x, 26.x is ordinary on some networks), so the launcher says "may be".
inline const char* VpnGuess(uint32_t ip) {
  const uint32_t a = ip >> 24, b = (ip >> 16) & 0xFF;
  if (a == 26) return "Radmin";
  if (a == 25) return "Hamachi";
  if (a == 100 && b >= 64 && b <= 127) return "Tailscale";  // 100.64.0.0/10, shared with carrier-grade NAT
  return "";
}

// One entry per distinct listable address, in the order given, as "26.1.2.3 (may be Radmin)".
inline std::vector<std::string> DescribeAddresses(const std::vector<uint32_t>& ips) {
  std::vector<std::string> out;
  std::vector<uint32_t> seen;
  for (uint32_t ip : ips) {
    if (!IsListableAddress(ip)) continue;
    bool dup = false;
    for (uint32_t s : seen) dup |= (s == ip);
    if (dup) continue;
    seen.push_back(ip);
    std::string line = DottedAddress(ip);
    const std::string g = VpnGuess(ip);
    if (!g.empty()) line += " (may be " + g + ")";
    out.push_back(line);
  }
  return out;
}

// The heading over the list under "Join by address" (one line per address after it): what a host reads out to a friend.
// Empty when there is nothing to show.
inline std::string YourAddressesHeading(const std::vector<std::string>& described) {
  return described.empty() ? "" : "This computer's addresses (a friend can type one in Join by address):";
}

// The addresses of every up, non-loopback IPv4 adapter (unfiltered beyond that: pass them through DescribeAddresses).
std::vector<uint32_t> EnumerateLocalAddresses();

}  // namespace bots::setup
