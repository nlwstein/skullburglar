// See local_addrs.h.
#include "local_addrs.h"

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#endif

namespace bots::setup {

#ifdef _WIN32
std::vector<uint32_t> EnumerateLocalAddresses() {
  std::vector<uint32_t> out;
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return out;
  SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s != INVALID_SOCKET) {
    INTERFACE_INFO info[64];
    DWORD bytes = 0;
    if (WSAIoctl(s, SIO_GET_INTERFACE_LIST, nullptr, 0, info, sizeof(info), &bytes, nullptr, nullptr) == 0) {
      for (DWORD i = 0; i < bytes / sizeof(INTERFACE_INFO); ++i) {
        if (!(info[i].iiFlags & IFF_UP) || (info[i].iiFlags & IFF_LOOPBACK)) continue;
        if (info[i].iiAddress.Address.sa_family != AF_INET) continue;
        out.push_back(ntohl(info[i].iiAddress.AddressIn.sin_addr.s_addr));
      }
    }
    closesocket(s);
  }
  WSACleanup();
  return out;
}
#else
std::vector<uint32_t> EnumerateLocalAddresses() {
  std::vector<uint32_t> out;
  ifaddrs* list = nullptr;
  if (getifaddrs(&list) != 0) return out;
  for (const ifaddrs* p = list; p; p = p->ifa_next) {
    if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
    if (!(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK)) continue;
    out.push_back(ntohl(reinterpret_cast<const sockaddr_in*>(p->ifa_addr)->sin_addr.s_addr));
  }
  freeifaddrs(list);
  return out;
}
#endif

}  // namespace bots::setup
