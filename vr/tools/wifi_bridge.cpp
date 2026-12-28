// SPDX-License-Identifier: GPL-3.0-or-later

// Lightweight Quest 3 shell-UID Wi-Fi, DNS & Battery bridge for ikernel:
// - Holds an exclusive fcntl write lock on <home>/network-dns.lock and atomically publishes
//   <home>/network-v4 and <home>/network-dns matching Android NetworkLink.java / kernel/bsd_net.cpp.
// - Connects to ikernel's --wifi-socket as the same shell UID (satisfying SO_PEERCRED),
//   streaming live 'IDWF' (wifi::Report) and 'IDWS' (wifi::ScanEntry[]) parsed from Quest 3's
//   dumpsys connectivity / cmd wifi list-scan-results, and answering 'IDWC' scan commands.
// - Optionally connects to ikernel's --battery-socket as the same shell UID, streaming live
//   'IDBT' (battery::Report) parsed from Quest 3's dumpsys battery.

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "bridge_parsers.h"

namespace {

using namespace idroid_bridge;

std::atomic<bool> g_stop{false};

void on_signal(int) {
  g_stop.store(true, std::memory_order_release);
}

std::string run_capture(const char* cmd) {
  std::string out;
  FILE* fp = popen(cmd, "r");
  if (!fp) return out;
  char buf[4096];
  while (size_t n = fread(buf, 1, sizeof(buf), fp)) {
    out.append(buf, n);
    if (out.size() > 512 * 1024) break;
  }
  pclose(fp);
  return out;
}

LiveNetState query_live_wifi() {
  std::string conn = run_capture("dumpsys connectivity 2>/dev/null | grep 'ni{WIFI CONNECTED' | head -n 1");
  std::string ip_fb;
  if (conn.empty() || conn.find("LinkAddresses: [") == std::string::npos) {
    ip_fb = run_capture("ip -4 addr show wlan0 2>/dev/null");
  }
  return parse_dumpsys_connectivity(conn, ip_fb);
}

std::vector<ScanEntry> query_scan_results(const Report& current) {
  std::string raw = run_capture("cmd wifi list-scan-results 2>/dev/null");
  return parse_scan_results(raw, current);
}

bool query_live_battery(BatteryReport& out) {
  std::string raw = run_capture("dumpsys battery 2>/dev/null");
  return parse_dumpsys_battery(raw, out);
}

uint32_t resolve_ifindex(const std::string& iface) {
  uint32_t idx = if_nametoindex(iface.c_str());
  if (idx > 0) return idx;
  std::string cmd = "ip -o link show " + iface + " 2>/dev/null";
  std::string out = run_capture(cmd.c_str());
  if (!out.empty()) {
    int parsed = atoi(out.c_str());
    if (parsed > 0) return static_cast<uint32_t>(parsed);
  }
  return 0;
}

bool publish_network_files(const std::string& home, const LiveNetState& st) {
  {
    std::string dns_tmp = home + "/network-dns.tmp";
    std::string dns_dst = home + "/network-dns";
    FILE* f = fopen(dns_tmp.c_str(), "wb");
    if (f) {
      for (const auto& ip : st.dns_v4) {
        fprintf(f, "%s\n", ip.c_str());
      }
      fclose(f);
      rename(dns_tmp.c_str(), dns_dst.c_str());
    }
  }

  std::string v4_tmp = home + "/network-v4.tmp";
  std::string v4_dst = home + "/network-v4";
  FILE* f = fopen(v4_tmp.c_str(), "wb");
  if (!f) return false;
  if (st.report.ipv4_addr != 0) {
    uint32_t ifidx = resolve_ifindex(st.iface);
    uint32_t flags = (st.report.ipv4_gw ? 1u : 0u) | 2u | 4u | 32u;
    if (ifidx > 0 && ifidx <= 0xffffffu) flags |= (ifidx << 8);
    uint32_t rec[4] = {
        st.report.ipv4_addr,
        st.report.ipv4_mask,
        st.report.ipv4_gw,
        htonl(flags),
    };
    fwrite(rec, sizeof(rec), 1, f);
  }
  fclose(f);
  return rename(v4_tmp.c_str(), v4_dst.c_str()) == 0;
}

bool send_all(int fd, const void* data, size_t len) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  while (len > 0) {
    ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    len -= static_cast<size_t>(n);
  }
  return true;
}

bool send_report(int fd, const Report& r) {
  uint8_t buf[4 + sizeof(Report)];
  memcpy(buf, &kReportMagic, 4);
  memcpy(buf + 4, &r, sizeof(Report));
  return send_all(fd, buf, sizeof(buf));
}

bool send_scans(int fd, uint32_t seq, const std::vector<ScanEntry>& scans) {
  const uint32_t count = static_cast<uint32_t>(std::min(scans.size(), kMaxScanResults));
  uint32_t hdr[3] = {kScanMagic, seq, count};
  if (!send_all(fd, hdr, sizeof(hdr))) return false;
  if (count > 0) {
    return send_all(fd, scans.data(), static_cast<size_t>(count) * sizeof(ScanEntry));
  }
  return true;
}

bool send_battery(int fd, const BatteryReport& b) {
  uint8_t buf[4 + sizeof(BatteryReport)];
  memcpy(buf, &kBatteryMagic, 4);
  memcpy(buf + 4, &b, sizeof(BatteryReport));
  return send_all(fd, buf, sizeof(buf));
}

int connect_unix(const std::string& path) {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.empty() || path.size() >= sizeof(addr.sun_path)) {
    close(fd);
    return -1;
  }
  socklen_t alen = sizeof(addr);
  if (path[0] == '@') {
    memcpy(addr.sun_path, path.data(), path.size());
    addr.sun_path[0] = '\0';
    alen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size());
  } else {
    memcpy(addr.sun_path, path.c_str(), path.size() + 1);
  }
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), alen) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

void run_battery_thread(const std::string& sock_path) {
  while (!g_stop.load(std::memory_order_acquire)) {
    int fd = connect_unix(sock_path);
    if (fd < 0) {
      usleep(200000);
      continue;
    }

    BatteryReport br{};
    if (!query_live_battery(br) || !send_battery(fd, br)) {
      close(fd);
      usleep(200000);
      continue;
    }
    fprintf(stderr, "wifi-bridge: battery connected to %s (level=%d%% status=%d plugged=%d temp=%.1fC mv=%d)\n",
            sock_path.c_str(), br.percent, br.status, br.plugged, br.temperature * 0.1, br.voltage);

    int idle_ticks = 0;
    while (!g_stop.load(std::memory_order_acquire)) {
      pollfd p{fd, POLLIN, 0};
      int pr = poll(&p, 1, 1000);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (pr > 0) {
        if (p.revents & (POLLHUP | POLLERR | POLLNVAL)) break;
        char drain[64];
        if (recv(fd, drain, sizeof(drain), MSG_DONTWAIT) == 0) break;
      } else if (++idle_ticks >= 15) {
        idle_ticks = 0;
        if (query_live_battery(br)) {
          if (!send_battery(fd, br)) break;
        }
      }
    }
    close(fd);
  }
}

}  // namespace

int main(int argc, char** argv) {
  setvbuf(stderr, nullptr, _IOLBF, 0);
  if (argc >= 2 && strcmp(argv[1], "--probe") == 0) {
    LiveNetState st = query_live_wifi();
    auto scans = query_scan_results(st.report);
    char ip[INET_ADDRSTRLEN]{}, gw[INET_ADDRSTRLEN]{};
    in_addr a{st.report.ipv4_addr}, g{st.report.ipv4_gw};
    inet_ntop(AF_INET, &a, ip, sizeof(ip));
    inet_ntop(AF_INET, &g, gw, sizeof(gw));
    std::string ssid(reinterpret_cast<const char*>(st.report.ssid), st.report.ssid_len);
    printf("wifi-bridge probe: iface=%s ifidx=%u assoc=%u ssid='%s' rssi=%d freq=%u speed=%u sec=%u ip=%s/%d gw=%s dns=%zu scans=%zu\n",
           st.iface.c_str(), resolve_ifindex(st.iface), st.report.associated, ssid.c_str(),
           st.report.rssi, st.report.frequency, st.report.link_speed, st.report.security,
           ip, st.prefix_len, gw, st.dns_v4.size(), scans.size());
    for (size_t i = 0; i < std::min<size_t>(5, scans.size()); ++i) {
      std::string s(reinterpret_cast<const char*>(scans[i].ssid), scans[i].ssid_len);
      printf("  ap[%zu]: '%s' rssi=%d freq=%u sec=%u\n", i, s.c_str(), scans[i].rssi,
             scans[i].frequency, scans[i].security);
    }
    BatteryReport br{};
    if (query_live_battery(br)) {
      printf("battery probe: level=%d%% status=%d plugged=%d present=%d temp=%.1fC voltage=%dmV charge=%dmAh\n",
             br.percent, br.status, br.plugged, br.present, br.temperature * 0.1, br.voltage, br.charge);
    }
    return 0;
  }

  if (argc < 3) {
    fprintf(stderr, "usage: wifi-bridge <home-dir> <wifi-sock-path> [battery-sock-path] | --probe\n");
    return 2;
  }

  signal(SIGPIPE, SIG_IGN);
  signal(SIGTERM, on_signal);
  signal(SIGINT, on_signal);

  const std::string home = argv[1];
  const std::string sock_path = argv[2];
  const std::string battery_sock = (argc >= 4) ? argv[3] : "";
  const std::string lock_path = home + "/network-dns.lock";

  int lock_fd = open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
  if (lock_fd >= 0) {
    struct flock fl{};
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    if (fcntl(lock_fd, F_SETLK, &fl) != 0) {
      fprintf(stderr, "wifi-bridge: warning: lock %s failed: %s\n", lock_path.c_str(), strerror(errno));
    }
  }

  std::thread battery_worker;
  if (!battery_sock.empty()) {
    battery_worker = std::thread(run_battery_thread, battery_sock);
  }

  LiveNetState st = query_live_wifi();
  publish_network_files(home, st);
  fprintf(stderr, "wifi-bridge: published network-v4/dns in %s (iface=%s assoc=%u dns=%zu)\n",
          home.c_str(), st.iface.c_str(), st.report.associated, st.dns_v4.size());
  uint32_t scan_seq = 1;

  while (!g_stop.load(std::memory_order_acquire)) {
    int fd = connect_unix(sock_path);
    if (fd < 0) {
      usleep(200000);
      continue;
    }

    st = query_live_wifi();
    publish_network_files(home, st);
    auto scans = query_scan_results(st.report);
    if (!send_report(fd, st.report) || !send_scans(fd, scan_seq++, scans)) {
      close(fd);
      usleep(200000);
      continue;
    }
    {
      std::string ssid(reinterpret_cast<const char*>(st.report.ssid), st.report.ssid_len);
      fprintf(stderr, "wifi-bridge: connected to %s (assoc=%u ssid='%s' rssi=%d freq=%u scans=%zu)\n",
              sock_path.c_str(), st.report.associated, ssid.c_str(), st.report.rssi,
              st.report.frequency, scans.size());
    }

    int idle_ticks = 0;
    while (!g_stop.load(std::memory_order_acquire)) {
      pollfd p{fd, POLLIN, 0};
      int pr = poll(&p, 1, 1000);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (pr > 0) {
        if (p.revents & (POLLHUP | POLLERR | POLLNVAL)) break;
        if (p.revents & POLLIN) {
          Command cmd{};
          ssize_t n = recv(fd, &cmd, sizeof(cmd), 0);
          if (n <= 0) break;
          if (n == static_cast<ssize_t>(sizeof(cmd)) && cmd.magic == kCommandMagic && cmd.op == 1) {
            st = query_live_wifi();
            publish_network_files(home, st);
            scans = query_scan_results(st.report);
            fprintf(stderr, "wifi-bridge: scan cmd seq=%u -> %zu APs\n", cmd.seq, scans.size());
            if (!send_report(fd, st.report) || !send_scans(fd, cmd.seq ? cmd.seq : scan_seq++, scans)) break;
            idle_ticks = 0;
          }
        }
      } else {
        if (++idle_ticks >= 12) {
          idle_ticks = 0;
          st = query_live_wifi();
          publish_network_files(home, st);
          if (!send_report(fd, st.report)) break;
        }
      }
    }
    close(fd);
    fprintf(stderr, "wifi-bridge: disconnected from %s\n", sock_path.c_str());
  }

  if (battery_worker.joinable()) battery_worker.join();
  unlink((home + "/network-v4").c_str());
  unlink((home + "/network-dns").c_str());
  if (lock_fd >= 0) close(lock_fd);
  unlink(lock_path.c_str());
  return 0;
}
