// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <arpa/inet.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace idroid_bridge {

constexpr uint32_t kReportMagic = 0x46574449;   // 'IDWF'
constexpr uint32_t kScanMagic = 0x53574449;     // 'IDWS'
constexpr uint32_t kCommandMagic = 0x43574449;  // 'IDWC'
constexpr uint32_t kBatteryMagic = 0x54424449;  // 'IDBT'
constexpr size_t kMaxScanResults = 64;
constexpr size_t kMaxScanIeBytes = 512;

enum Security : uint8_t {
  kSecUnknown = 0,
  kSecOpen = 1,
  kSecWep = 2,
  kSecWpa2Psk = 3,
  kSecWpa3Sae = 4,
  kSecEap = 5,
};

struct Report {
  uint32_t powered = 0;
  uint32_t associated = 0;
  int32_t rssi = 0;
  uint32_t frequency = 0;
  uint32_t link_speed = 0;
  uint32_t ipv4_addr = 0;
  uint32_t ipv4_mask = 0;
  uint32_t ipv4_gw = 0;
  uint32_t ssid_len = 0;
  uint8_t ssid[32]{};
  uint8_t bssid[6]{};
  uint8_t security = 0;
  uint8_t reserved0 = 0;
  uint32_t reserved[2]{};
};
static_assert(sizeof(Report) == 84);

struct ScanEntry {
  int32_t rssi = -70;
  uint32_t frequency = 2437;
  uint16_t capability = 0;
  uint8_t security = 0;
  uint8_t ssid_len = 0;
  uint8_t ssid[32]{};
  uint8_t bssid[6]{};
  uint16_t ie_len = 0;
  uint8_t ies[kMaxScanIeBytes]{};
};
static_assert(sizeof(ScanEntry) == 564);

struct Command {
  uint32_t magic = 0;
  uint32_t seq = 0;
  uint32_t op = 0;
  uint32_t arg = 0;
};
static_assert(sizeof(Command) == 16);

// Mirrors idroid::battery::Report in kernel/battery.h (36 bytes; 40 bytes on wire with 'IDBT').
struct BatteryReport {
  int32_t percent = 50;      // 0..100
  int32_t status = 3;        // 1=unknown, 2=charging, 3=discharging, 4=not_charging, 5=full
  int32_t plugged = 0;       // 1=AC, 2=USB, 4=Wireless
  int32_t present = 1;       // 0 or 1
  int32_t temperature = 250; // 0.1 C
  int32_t voltage = 4000;    // mV
  int32_t current = 0;       // mA (+ charging, - discharging)
  int32_t charge = -1;       // mAh (-1 unknown)
  int32_t cycles = -1;       // -1 unknown
};
static_assert(sizeof(BatteryReport) == 36);

struct LiveNetState {
  Report report{};
  int prefix_len = 24;
  std::string iface = "wlan0";
  std::vector<std::string> dns_v4;
};

inline bool parse_mac(const std::string& s, uint8_t out[6]) {
  unsigned b[6]{};
  if (sscanf(s.c_str(), "%2x:%2x:%2x:%2x:%2x:%2x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
    return false;
  }
  for (int i = 0; i < 6; ++i) out[i] = static_cast<uint8_t>(b[i]);
  return true;
}

inline uint32_t prefix_to_mask_be(int prefix) {
  if (prefix <= 0) return 0;
  if (prefix >= 32) return 0xffffffffu;
  return htonl(~0u << (32 - prefix));
}

inline uint8_t parse_security_flags(const std::string& flags) {
  if (flags.find("SAE") != std::string::npos || flags.find("WPA3") != std::string::npos) return kSecWpa3Sae;
  if (flags.find("EAP") != std::string::npos) return kSecEap;
  if (flags.find("WPA2") != std::string::npos || flags.find("RSN") != std::string::npos ||
      flags.find("WPA") != std::string::npos || flags.find("PSK") != std::string::npos) {
    return kSecWpa2Psk;
  }
  if (flags.find("WEP") != std::string::npos) return kSecWep;
  if (flags.find("ESS") != std::string::npos) return kSecOpen;
  return kSecUnknown;
}

inline uint8_t parse_security_type_num(int sec_type) {
  switch (sec_type) {
    case 0: return kSecOpen;
    case 1: return kSecWep;
    case 2: return kSecWpa2Psk;
    case 3:
    case 5:
    case 9: return kSecEap;
    case 4: return kSecWpa3Sae;
    default: return kSecWpa2Psk;
  }
}

inline LiveNetState parse_dumpsys_connectivity(const std::string& conn, const std::string& ip_fallback) {
  LiveNetState st{};
  st.report.powered = 1;

  if (!conn.empty()) {
    st.report.associated = 1;

    size_t pos = conn.find("InterfaceName: ");
    if (pos != std::string::npos) {
      pos += 15;
      size_t end = conn.find_first_of(" ,}]", pos);
      if (end != std::string::npos && end > pos) st.iface = conn.substr(pos, end - pos);
    }

    pos = conn.find("LinkAddresses: [");
    if (pos != std::string::npos) {
      size_t end = conn.find(']', pos);
      if (end != std::string::npos) {
        std::string list = conn.substr(pos + 16, end - (pos + 16));
        size_t i = 0;
        while (i < list.size()) {
          while (i < list.size() && (list[i] == ' ' || list[i] == ',')) ++i;
          size_t j = list.find_first_of(" ,", i);
          if (j == std::string::npos) j = list.size();
          std::string tok = list.substr(i, j - i);
          i = j;
          size_t slash = tok.find('/');
          if (slash != std::string::npos && tok.find(':') == std::string::npos) {
            in_addr addr{};
            if (inet_pton(AF_INET, tok.substr(0, slash).c_str(), &addr) == 1) {
              int pfx = atoi(tok.substr(slash + 1).c_str());
              st.report.ipv4_addr = addr.s_addr;
              st.prefix_len = std::clamp(pfx, 1, 32);
              st.report.ipv4_mask = prefix_to_mask_be(st.prefix_len);
              break;
            }
          }
        }
      }
    }

    pos = conn.find("0.0.0.0/0 -> ");
    if (pos != std::string::npos) {
      pos += 13;
      size_t end = conn.find_first_of(" ,}]", pos);
      std::string gw = conn.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
      in_addr addr{};
      if (inet_pton(AF_INET, gw.c_str(), &addr) == 1) st.report.ipv4_gw = addr.s_addr;
    }

    pos = conn.find("DnsAddresses: [");
    if (pos != std::string::npos) {
      size_t end = conn.find(']', pos);
      if (end != std::string::npos) {
        std::string list = conn.substr(pos + 15, end - (pos + 15));
        size_t i = 0;
        while (i < list.size() && st.dns_v4.size() < 4) {
          while (i < list.size() && (list[i] == ' ' || list[i] == ',' || list[i] == '/')) ++i;
          size_t j = list.find_first_of(" ,", i);
          if (j == std::string::npos) j = list.size();
          std::string tok = list.substr(i, j - i);
          i = j;
          in_addr addr{};
          if (tok.find(':') == std::string::npos && inet_pton(AF_INET, tok.c_str(), &addr) == 1) {
            uint32_t h = ntohl(addr.s_addr);
            if (h != 0 && (h >> 24) != 127) st.dns_v4.push_back(tok);
          }
        }
      }
    }

    pos = conn.find("SSID: \"");
    if (pos != std::string::npos) {
      pos += 7;
      size_t end = conn.find('"', pos);
      if (end != std::string::npos && end > pos) {
        std::string ssid = conn.substr(pos, std::min<size_t>(32, end - pos));
        st.report.ssid_len = static_cast<uint32_t>(ssid.size());
        memcpy(st.report.ssid, ssid.data(), ssid.size());
      }
    }
    pos = conn.find("BSSID: ");
    if (pos != std::string::npos) {
      parse_mac(conn.substr(pos + 7, 17), st.report.bssid);
    }
    pos = conn.find("Security type: ");
    if (pos != std::string::npos) {
      st.report.security = parse_security_type_num(atoi(conn.c_str() + pos + 15));
    }
    pos = conn.find("RSSI: ");
    if (pos != std::string::npos) {
      st.report.rssi = atoi(conn.c_str() + pos + 6);
    }
    pos = conn.find("Link speed: ");
    if (pos != std::string::npos) {
      st.report.link_speed = static_cast<uint32_t>(std::max(0, atoi(conn.c_str() + pos + 12)));
    }
    pos = conn.find("Frequency: ");
    if (pos != std::string::npos) {
      st.report.frequency = static_cast<uint32_t>(std::max(0, atoi(conn.c_str() + pos + 11)));
    }
  }

  if (st.report.ipv4_addr == 0 && !ip_fallback.empty()) {
    size_t pos = ip_fallback.find("inet ");
    if (pos != std::string::npos) {
      pos += 5;
      size_t slash = ip_fallback.find('/', pos);
      if (slash != std::string::npos) {
        in_addr addr{};
        if (inet_pton(AF_INET, ip_fallback.substr(pos, slash - pos).c_str(), &addr) == 1) {
          st.report.ipv4_addr = addr.s_addr;
          st.prefix_len = std::clamp(atoi(ip_fallback.c_str() + slash + 1), 1, 32);
          st.report.ipv4_mask = prefix_to_mask_be(st.prefix_len);
          st.report.associated = 1;
        }
      }
    }
  }
  if (st.report.associated && st.report.ssid_len == 0) {
    const char* fb = "Quest 3 Wi-Fi";
    st.report.ssid_len = static_cast<uint32_t>(strlen(fb));
    memcpy(st.report.ssid, fb, st.report.ssid_len);
    st.report.security = kSecWpa2Psk;
    if (st.report.rssi == 0) st.report.rssi = -50;
    if (st.report.frequency == 0) st.report.frequency = 5745;
    if (st.report.link_speed == 0) st.report.link_speed = 866;
  }
  if (st.report.associated && st.report.bssid[0] == 0 && st.report.bssid[1] == 0 &&
      st.report.bssid[2] == 0 && st.report.bssid[3] == 0) {
    const uint8_t fb_mac[6] = {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x02};
    memcpy(st.report.bssid, fb_mac, 6);
  }
  if (st.dns_v4.empty() && st.report.ipv4_gw != 0) {
    char gw_str[INET_ADDRSTRLEN]{};
    in_addr a{st.report.ipv4_gw};
    if (inet_ntop(AF_INET, &a, gw_str, sizeof(gw_str))) st.dns_v4.emplace_back(gw_str);
  }
  return st;
}

inline std::vector<ScanEntry> parse_scan_results(const std::string& raw, const Report& current) {
  std::vector<ScanEntry> out;
  size_t line_start = 0;
  bool has_current = false;

  while (line_start < raw.size() && out.size() < kMaxScanResults) {
    size_t line_end = raw.find('\n', line_start);
    if (line_end == std::string::npos) line_end = raw.size();
    std::string line = raw.substr(line_start, line_end - line_start);
    line_start = line_end + 1;

    size_t p = 0;
    while (p < line.size() && isspace(static_cast<unsigned char>(line[p]))) ++p;
    if (p + 17 >= line.size() || line[p + 2] != ':' || line[p + 5] != ':') continue;

    ScanEntry e{};
    if (!parse_mac(line.substr(p, 17), e.bssid)) continue;
    p += 17;

    auto next_tok = [&]() -> std::string {
      while (p < line.size() && isspace(static_cast<unsigned char>(line[p]))) ++p;
      size_t s = p;
      while (p < line.size() && !isspace(static_cast<unsigned char>(line[p]))) ++p;
      return line.substr(s, p - s);
    };
    std::string freq_tok = next_tok();
    std::string rssi_tok = next_tok();
    std::string age_tok = next_tok();
    if (freq_tok.empty() || rssi_tok.empty() || age_tok.empty()) continue;

    e.frequency = static_cast<uint32_t>(std::max(0, atoi(freq_tok.c_str())));
    e.rssi = atoi(rssi_tok.c_str());

    size_t flag_pos = line.find('[', p);
    if (flag_pos == std::string::npos) continue;
    std::string ssid = line.substr(p, flag_pos - p);
    size_t s0 = 0;
    while (s0 < ssid.size() && isspace(static_cast<unsigned char>(ssid[s0]))) ++s0;
    size_t s1 = ssid.size();
    while (s1 > s0 && isspace(static_cast<unsigned char>(ssid[s1 - 1]))) --s1;
    ssid = ssid.substr(s0, s1 - s0);
    if (ssid.empty()) continue;
    if (ssid.size() > 32) ssid.resize(32);
    e.ssid_len = static_cast<uint8_t>(ssid.size());
    memcpy(e.ssid, ssid.data(), ssid.size());
    e.security = parse_security_flags(line.substr(flag_pos));

    bool merged = false;
    for (auto& prev : out) {
      if (prev.ssid_len == e.ssid_len && memcmp(prev.ssid, e.ssid, e.ssid_len) == 0) {
        if (e.rssi > prev.rssi) prev = e;
        merged = true;
        break;
      }
    }
    if (!merged) out.push_back(e);
    if (current.associated && e.ssid_len == current.ssid_len &&
        memcmp(e.ssid, current.ssid, e.ssid_len) == 0) {
      has_current = true;
    }
  }

  if (current.associated && current.ssid_len > 0 && !has_current) {
    ScanEntry cur{};
    cur.rssi = current.rssi ? current.rssi : -50;
    cur.frequency = current.frequency ? current.frequency : 5745;
    cur.security = current.security ? current.security : kSecWpa2Psk;
    cur.ssid_len = static_cast<uint8_t>(std::min<uint32_t>(32, current.ssid_len));
    memcpy(cur.ssid, current.ssid, cur.ssid_len);
    memcpy(cur.bssid, current.bssid, 6);
    if (out.size() >= kMaxScanResults) out.pop_back();
    out.insert(out.begin(), cur);
  }
  return out;
}

inline bool parse_dumpsys_battery(const std::string& raw, BatteryReport& out) {
  out = BatteryReport{};
  int level = -1;
  int scale = 100;
  int ac = 0, usb = 0, wireless = 0;
  int status = 0;
  bool found_any = false;

  size_t line_start = 0;
  while (line_start < raw.size()) {
    size_t line_end = raw.find('\n', line_start);
    if (line_end == std::string::npos) line_end = raw.size();
    std::string line = raw.substr(line_start, line_end - line_start);
    line_start = line_end + 1;

    size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    std::string key = line.substr(0, colon);
    std::string val = line.substr(colon + 1);
    auto trim = [](std::string& s) {
      size_t a = 0;
      while (a < s.size() && isspace(static_cast<unsigned char>(s[a]))) ++a;
      size_t b = s.size();
      while (b > a && isspace(static_cast<unsigned char>(s[b - 1]))) --b;
      s = s.substr(a, b - a);
    };
    trim(key);
    trim(val);
    if (key == "AC powered") {
      ac = (val == "true") ? 1 : 0;
      found_any = true;
    } else if (key == "USB powered") {
      usb = (val == "true") ? 2 : 0;
      found_any = true;
    } else if (key == "Wireless powered") {
      wireless = (val == "true") ? 4 : 0;
      found_any = true;
    } else if (key == "level") {
      level = atoi(val.c_str());
      found_any = true;
    } else if (key == "scale") {
      int sc = atoi(val.c_str());
      if (sc > 0) scale = sc;
    } else if (key == "status") {
      status = atoi(val.c_str());
      found_any = true;
    } else if (key == "present") {
      out.present = (val == "false" || val == "0") ? 0 : 1;
    } else if (key == "temperature") {
      out.temperature = std::clamp(atoi(val.c_str()), -2731, 2000);
    } else if (key == "voltage") {
      out.voltage = std::clamp(atoi(val.c_str()), 0, 100000);
    } else if (key == "Charge counter") {
      long long uah = atoll(val.c_str());
      if (uah > 0) out.charge = static_cast<int32_t>(std::min<long long>(uah / 1000, 100000));
    } else if (key == "cycle count" || key == "Cycle count") {
      int cy = atoi(val.c_str());
      if (cy >= 0) out.cycles = cy;
    }
  }

  if (!found_any || level < 0) return false;
  out.percent = std::clamp((level * 100) / scale, 0, 100);
  out.plugged = ac | usb | wireless;
  if (status >= 1 && status <= 5) {
    out.status = status;
  } else if (out.plugged > 0) {
    out.status = (out.percent >= 100) ? 5 : 2;
  } else {
    out.status = 3;
  }
  out.current = 0;
  return true;
}

}  // namespace idroid_bridge
