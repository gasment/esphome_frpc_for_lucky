#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace esphome::frpc {

static constexpr uint32_t FRPC_CONFIG_SCHEMA = 1;
static constexpr size_t FRPC_MAX_PROXIES = 4;

struct ProxyConfig {
  bool enabled{false};
  char name[33]{};
  char local_ip[64]{"127.0.0.1"};
  uint16_t local_port{0};
  uint16_t remote_port{0};
};

struct FrpcConfig {
  bool enabled{false};
  char server_addr[128]{};
  uint16_t server_port{7000};
  char user[64]{};
  char token[128]{};
  bool scope_heartbeats{false};
  bool scope_new_work_conns{false};
  uint16_t connect_timeout_s{10};
  uint32_t tcp_keepalive_s{7200};
  uint8_t pool_count{0};
  bool tcp_mux{true};
  uint16_t tcp_mux_keepalive_s{30};
  int16_t heartbeat_interval_s{30};
  uint16_t heartbeat_timeout_s{90};
  bool tls_enable{true};
  // 与 lucky frpc 默认一致：启用 TLS 时不发送 0x17 特殊字节。
  bool disable_custom_tls_first_byte{true};
  // 与 lucky frpc 默认一致：不跳过证书验证。
  bool tls_skip_verify{false};
  char tls_server_name[128]{};
  uint8_t proxy_count{1};
  ProxyConfig proxies[FRPC_MAX_PROXIES]{};
};

struct StoredConfig {
  uint32_t magic;
  uint32_t schema;
  uint32_t generation;
  uint32_t payload_size;
  FrpcConfig config;
  uint32_t crc32;
};

class ConfigStore {
 public:
  bool begin();
  bool load_active(FrpcConfig &config, uint32_t &generation, std::string &error);
  bool stage(const FrpcConfig &config, uint32_t &generation, uint8_t &slot, std::string &error);
  bool commit(uint8_t slot, uint32_t generation, std::string &error);
  bool discard(uint8_t slot, std::string &error);
  static bool validate(const FrpcConfig &config, std::string &error);
  static void defaults(FrpcConfig &config);

 private:
  bool read_slot_(uint8_t slot, StoredConfig &stored);
  bool write_slot_(uint8_t slot, const StoredConfig &stored);
  uint8_t active_slot_{0};
};

}  // namespace esphome::frpc
