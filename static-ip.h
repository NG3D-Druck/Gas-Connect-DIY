#pragma once

#include <atomic>
#include <cstring>
#include <string>

#include <esp_event.h>
#include <esp_netif.h>
#include <esp_netif_net_stack.h>
#include <esp_wifi.h>
#include <lwip/etharp.h>
#include <lwip/netif.h>

#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

// Static IP address, set at runtime. ESPHome only takes a static address
// from the config at build time, so it is applied with ESP-IDF calls as soon as
// the Wi-Fi is connected (same way as the static_ip example of ESP-IDF).
namespace static_ip {

static const char *const TAG = "static_ip";

// Seconds the gateway may stay silent before the device falls back to DHCP
static constexpr uint32_t GATEWAY_TIMEOUT_S = 120;

// Address in use until the next restart; written once on boot, before the
// event handler that reads it is registered
static bool enabled = false;
static esp_netif_ip_info_t ip_info;
static esp_ip4_addr_t dns_server;

static std::atomic<bool> fallback{false};  // gateway not reachable, DHCP until the next restart
static bool confirmed = false;             // the gateway answered since the last restart
static uint32_t waiting_s = 0;

// Strict a.b.c.d with decimal numbers only; the result is in host byte order
static bool parse(const char *text, uint32_t &out) {
  uint32_t value = 0;
  for (int part = 0; part < 4; part++) {
    if (part > 0 && *text++ != '.') return false;
    int digits = 0;
    uint32_t number = 0;
    while (*text >= '0' && *text <= '9' && digits < 4) {
      number = number * 10 + (*text++ - '0');
      digits++;
    }
    if (digits < 1 || digits > 3 || number > 255) return false;
    value = (value << 8) | number;
  }
  out = value;
  return *text == '\0';
}

// Returns what is wrong with the settings, nullptr if they can be used.
// With DHCP the fields do not matter.
static const char *check(bool use_static, const char *ip_text, const char *mask_text, const char *gateway_text,
                         const char *dns_text) {
  if (!use_static) return nullptr;
  if (ip_text[0] == '\0') return "Enter the static IP address";
  uint32_t ip, mask = 0xFFFFFF00, gateway, dns;
  if (!parse(ip_text, ip)) return "IP address is invalid";
  if (mask_text[0] != '\0' && !parse(mask_text, mask)) return "Subnet mask is invalid";
  const uint32_t host_bits = ~mask;
  // Ones followed by zeros, /8 to /30
  if ((host_bits & (host_bits + 1)) != 0 || host_bits < 3 || host_bits > 0x00FFFFFF) return "Subnet mask is invalid";
  const uint32_t first = ip >> 24;
  if (first == 0 || first == 127 || first >= 224 || (ip & host_bits) == 0 || (ip & host_bits) == host_bits)
    return "IP address cannot be used for a device";
  if (gateway_text[0] == '\0') return "Enter the gateway too";
  if (!parse(gateway_text, gateway)) return "Gateway is invalid";
  if (gateway == ip) return "IP address and gateway are the same";
  if ((gateway & mask) != (ip & mask) || (gateway & host_bits) == 0 || (gateway & host_bits) == host_bits)
    return "Gateway is not in the same network";
  if (dns_text[0] != '\0' && (!parse(dns_text, dns) || dns == 0)) return "DNS server is invalid";
  return nullptr;
}

// Takes over the settings on boot
static void load(bool use_static, const char *ip_text, const char *mask_text, const char *gateway_text,
                 const char *dns_text) {
  if (!use_static) return;
  const char *error = check(true, ip_text, mask_text, gateway_text, dns_text);
  if (error != nullptr) {
    ESP_LOGW(TAG, "%s, using DHCP", error);
    return;
  }
  uint32_t ip = 0, mask = 0xFFFFFF00, gateway = 0;
  parse(ip_text, ip);
  if (mask_text[0] != '\0') parse(mask_text, mask);
  parse(gateway_text, gateway);
  uint32_t dns = gateway;
  if (dns_text[0] != '\0') parse(dns_text, dns);
  ip_info.ip.addr = esp_netif_htonl(ip);
  ip_info.netmask.addr = esp_netif_htonl(mask);
  ip_info.gw.addr = esp_netif_htonl(gateway);
  dns_server.addr = esp_netif_htonl(dns);
  enabled = true;
}

static esp_netif_t *sta_netif() { return esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"); }

// Runs in the ESP-IDF event task on every (re)connection; ESPHome has started
// the DHCP client before
static void on_sta_connected(void *, esp_event_base_t, int32_t, void *) {
  if (fallback) return;
  esp_netif_t *netif = sta_netif();
  if (netif == nullptr) return;
  esp_err_t err = esp_netif_dhcpc_stop(netif);
  if (err == ESP_OK || err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) err = esp_netif_set_ip_info(netif, &ip_info);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Setting the address failed: %s", esp_err_to_name(err));
    esp_netif_dhcpc_start(netif);
    return;
  }
  esp_netif_dns_info_t dns = {};
  dns.ip.type = ESP_IPADDR_TYPE_V4;
  dns.ip.u_addr.ip4 = dns_server;
  esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns);
}

// After the Wi-Fi setup, which creates the event loop and the interface
static void start() {
  if (!enabled) return;
  const esp_err_t err =
      esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, &on_sta_connected, nullptr);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Registering the event handler failed: %s", esp_err_to_name(err));
    enabled = false;
  }
}

// True if the gateway answered an ARP request; works with gateways that
// ignore pings and needs no internet connection
static bool gateway_answers(bool ask) {
  esp_netif_t *netif = sta_netif();
  if (netif == nullptr) return false;
  auto *lwip_netif = static_cast<struct netif *>(esp_netif_get_netif_impl(netif));
  if (lwip_netif == nullptr) return false;
  ip4_addr_t gateway;
  gateway.addr = ip_info.gw.addr;
  struct eth_addr *mac = nullptr;
  const ip4_addr_t *found = nullptr;
  esphome::LwIPLock lock;
  if (etharp_find_addr(lwip_netif, &gateway, &mac, &found) >= 0) return true;
  if (ask) etharp_request(lwip_netif, &gateway);
  return false;
}

// Called every second. A wrong address would leave the device unreachable, so
// it goes back to DHCP if the gateway never answers. Once it has answered, the
// address stays, even if the router is off later on.
static void check_gateway(bool wifi_connected, bool server_connected) {
  if (!enabled || fallback || confirmed || !wifi_connected) return;
  if (server_connected || gateway_answers(waiting_s % 5 == 0)) {
    confirmed = true;
    ESP_LOGI(TAG, "Static address in use");
    return;
  }
  if (++waiting_s < GATEWAY_TIMEOUT_S) return;
  ESP_LOGW(TAG, "Gateway not reachable, using DHCP until the next restart");
  fallback = true;
  // ESPHome reconnects and starts the DHCP client
  esp_wifi_disconnect();
}

// Line for the "IP address status" sensor
static std::string status(const char *error, bool changed, const char *apply_hint) {
  if (error != nullptr) return error;
  if (changed) return apply_hint;
  if (fallback) return "Gateway not reachable, using DHCP instead";
  if (enabled && !confirmed) return "Checking the gateway";
  esp_netif_ip_info_t current = {};
  esp_netif_t *netif = sta_netif();
  if (netif == nullptr || esp_netif_get_ip_info(netif, &current) != ESP_OK || current.ip.addr == 0)
    return "Not connected";
  char text[32];
  snprintf(text, sizeof(text), IPSTR " (%s)", IP2STR(&current.ip), enabled ? "static" : "DHCP");
  return text;
}

// Stores an address field; empty clears it
template<size_t N> static void store(char (&field)[N], const std::string &text, bool locked, const char *name) {
  uint32_t unused;
  if (locked) {
    ESP_LOGW("settings", "Settings are locked, unplug the device and plug it back in to change them");
  } else if (!text.empty() && (text.size() >= N || !parse(text.c_str(), unused))) {
    ESP_LOGW("settings", "Invalid %s '%s', use e.g. 192.168.1.50", name, text.c_str());
  } else {
    memset(field, 0, N);
    memcpy(field, text.c_str(), text.size());
  }
}

}  // namespace static_ip
