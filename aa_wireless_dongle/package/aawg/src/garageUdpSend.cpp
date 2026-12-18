#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fstream>
#include <net/if.h>
#include <netdb.h>
#include <sstream>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <syslog.h>
#include <unistd.h>

namespace {

// Returns true once `iface` has at least one completed ARP entry (Flags != 0x0)
// and zero incomplete (0x0) ARP entries pending resolution.
bool isArpResolvedOnIface(const std::string &targetIp,
                          const std::string &iface) {
  std::ifstream arpFile("/proc/net/arp");
  if (!arpFile.is_open()) {
    return true;
  }

  std::string line;
  if (!std::getline(arpFile, line)) {
    return true;
  }

  bool anyCompleteOnIface = false;
  bool anyPendingOnIface = false;
  bool targetComplete = false;

  while (std::getline(arpFile, line)) {
    std::istringstream iss(line);
    std::string ip, hwType, flags, hwAddr, mask, device;
    if (!(iss >> ip >> hwType >> flags >> hwAddr >> mask >> device)) {
      continue;
    }
    if (device != iface) {
      continue;
    }
    if (flags == "0x0" || hwAddr == "00:00:00:00:00:00") {
      anyPendingOnIface = true;
    } else {
      anyCompleteOnIface = true;
      if (ip == targetIp) {
        targetComplete = true;
      }
    }
  }

  if (targetComplete) {
    return true;
  }
  if (anyPendingOnIface) {
    return false;
  }
  return anyCompleteOnIface;
}

struct in_addr getSubnetBroadcast(const std::string &envPath) {
  struct in_addr bcastAddr {};
  bcastAddr.s_addr = INADDR_BROADCAST; // 255.255.255.255 fallback

  std::ifstream f(envPath);
  if (!f.is_open()) {
    f.open("/var/run/garage_env");
  }
  if (!f.is_open()) {
    return bcastAddr;
  }

  std::string line, ipStr, maskStr;
  while (std::getline(f, line)) {
    if (line.rfind("GARAGE_IP=", 0) == 0) {
      ipStr = line.substr(10);
      if (ipStr.size() >= 2 && ipStr.front() == '"' && ipStr.back() == '"') {
        ipStr = ipStr.substr(1, ipStr.size() - 2);
      }
    } else if (line.rfind("GARAGE_SUBNET=", 0) == 0) {
      maskStr = line.substr(14);
      if (maskStr.size() >= 2 && maskStr.front() == '"' && maskStr.back() == '"') {
        maskStr = maskStr.substr(1, maskStr.size() - 2);
      }
    }
  }

  if (!ipStr.empty() && !maskStr.empty()) {
    struct in_addr ip {}, mask {};
    if (inet_pton(AF_INET, ipStr.c_str(), &ip) == 1 &&
        inet_pton(AF_INET, maskStr.c_str(), &mask) == 1) {
      bcastAddr.s_addr = (ip.s_addr & mask.s_addr) | ~mask.s_addr;
    }
  }
  return bcastAddr;
}

} // namespace

int main(int argc, char *argv[]) {
  openlog("garage_udp_send", LOG_PID, LOG_DAEMON);

  if (argc != 4 && argc != 5) {
    fprintf(stderr, "Usage: %s <host> <port> <payload> [iface]\n", argv[0]);
    return 1;
  }

  const char *host = argv[1];
  const char *portStr = argv[2];
  const char *payload = argv[3];
  const char *ifaceArg =
      (argc >= 5 && argv[4][0] != '\0') ? argv[4] : getenv("GARAGE_IFACE");
  std::string iface = (ifaceArg && ifaceArg[0] != '\0') ? ifaceArg : "wlan1";
  if (iface.size() >= IFNAMSIZ) {
    iface.resize(IFNAMSIZ - 1);
  }
  const size_t payloadLen = strlen(payload);

  char *endPtr = nullptr;
  long portNum = strtol(portStr, &endPtr, 10);
  if (portStr[0] == '\0' || *endPtr != '\0' || portNum < 1 || portNum > 65535) {
    syslog(LOG_WARNING, "Invalid UDP port: %s", portStr);
    return 2;
  }

  struct sockaddr_in destAddr {};
  destAddr.sin_family = AF_INET;
  destAddr.sin_port = htons(static_cast<uint16_t>(portNum));

  // Fast-path numeric IPv4 addresses without touching NSS/DNS resolver
  if (inet_pton(AF_INET, host, &destAddr.sin_addr) != 1) {
    setenv("RES_OPTIONS", "timeout:1 attempts:1", 1);
    struct addrinfo hints {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;

    struct addrinfo *res = nullptr;
    int gaiErr = getaddrinfo(host, nullptr, &hints, &res);
    if (gaiErr != 0 || res == nullptr) {
      syslog(LOG_WARNING, "Failed to resolve %s: %s", host,
             gai_strerror(gaiErr));
      return 2;
    }
    destAddr.sin_addr =
        reinterpret_cast<const struct sockaddr_in *>(res->ai_addr)->sin_addr;
    freeaddrinfo(res);
  }

  char resolvedIp[INET_ADDRSTRLEN] = {};
  inet_ntop(AF_INET, &destAddr.sin_addr, resolvedIp, sizeof(resolvedIp));

  int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock < 0) {
    syslog(LOG_WARNING, "socket() failed: %s", strerror(errno));
    return 3;
  }

  int broadcastEnable = 1;
  (void)setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &broadcastEnable,
                   sizeof(broadcastEnable));
#ifdef SO_BINDTODEVICE
  (void)setsockopt(sock, SOL_SOCKET, SO_BINDTODEVICE, iface.c_str(),
                   static_cast<socklen_t>(iface.size() + 1));
#endif
  int tosVoice = 0xB8; // DSCP EF -> 802.11e WMM AC_VO (Voice priority)
  (void)setsockopt(sock, IPPROTO_IP, IP_TOS, &tosVoice, sizeof(tosVoice));
#ifdef SO_PRIORITY
  int skbPrio = 6;
  (void)setsockopt(sock, SOL_SOCKET, SO_PRIORITY, &skbPrio, sizeof(skbPrio));
#endif

  struct timeval tv {};
  tv.tv_sec = 1;
  tv.tv_usec = 0;
  (void)setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  struct sockaddr_in bcastDest = destAddr;
  struct in_addr bcastIp = getSubnetBroadcast("/var/run/garage_dhcp.env");
  bcastDest.sin_addr = bcastIp;

  char resolvedBcast[INET_ADDRSTRLEN] = {};
  inet_ntop(AF_INET, &bcastDest.sin_addr, resolvedBcast, sizeof(resolvedBcast));

  const bool isDifferentBcast =
      (destAddr.sin_addr.s_addr != bcastDest.sin_addr.s_addr);

  auto transmitPair = [&]() {
    (void)sendto(sock, payload, payloadLen, 0,
                 reinterpret_cast<const struct sockaddr *>(&destAddr),
                 sizeof(destAddr));
    if (isDifferentBcast) {
      (void)sendto(sock, payload, payloadLen, 0,
                   reinterpret_cast<const struct sockaddr *>(&bcastDest),
                   sizeof(bcastDest));
    }
  };

  // Stage 1: Immediate transmission burst (3x spaced 35ms).
  // Broadcast UDP bypasses ARP completely and hits the air interface instantly.
  for (int i = 0; i < 3; ++i) {
    transmitPair();
    if (i < 2) {
      usleep(35000);
    }
  }

  // Poll Layer-2 ARP resolution on `iface` up to 400ms for unicast target
  for (int i = 0; i < 20; ++i) {
    if (isArpResolvedOnIface(resolvedIp, iface)) {
      break;
    }
    usleep(20000);
  }

  // 200ms inter-stage pause to bridge transient 2.4 GHz RF collisions or channel hops
  usleep(200000);

  // Stage 2: Confirmatory staggered burst (3x spaced 40ms)
  for (int i = 0; i < 3; ++i) {
    transmitPair();
    if (i < 2) {
      usleep(40000);
    }
  }

  // Allow 120ms for Wi-Fi driver TX queue and MAC ACK completion before teardown
  usleep(120000);

  syslog(LOG_INFO,
         "Sent %zu UDP bytes (6x staggered burst: unicast %s + broadcast %s:%ld) via %s",
         payloadLen, resolvedIp, resolvedBcast, portNum, iface.c_str());
  close(sock);
  closelog();
  return 0;
}
