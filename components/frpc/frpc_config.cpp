#include "frpc_config.h"

#include <cstring>
#include "nvs.h"
#include "nvs_flash.h"

namespace esphome::frpc {
static constexpr uint32_t MAGIC = 0x46525043;  // FRPC

static uint32_t crc32_(const uint8_t *data, size_t length) {
  uint32_t crc = 0xffffffffU;
  while (length--) {
    crc ^= *data++;
    for (int i = 0; i < 8; i++) crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
  }
  return ~crc;
}

void ConfigStore::defaults(FrpcConfig &c) {
  c = FrpcConfig{};
  c.proxy_count = 1;
  std::strncpy(c.proxies[0].name, "esphome", sizeof(c.proxies[0].name) - 1);
}

bool ConfigStore::begin() {
  nvs_handle_t h;
  if (nvs_open("frpc_cfg", NVS_READWRITE, &h) != ESP_OK) return false;
  uint8_t slot = 0;
  if (nvs_get_u8(h, "active", &slot) == ESP_OK && slot <= 1) active_slot_ = slot;
  nvs_close(h);
  return true;
}

bool ConfigStore::read_slot_(uint8_t slot, StoredConfig &s) {
  nvs_handle_t h;
  if (nvs_open("frpc_cfg", NVS_READONLY, &h) != ESP_OK) return false;
  size_t len = sizeof(s);
  esp_err_t rc = nvs_get_blob(h, slot ? "slot_b" : "slot_a", &s, &len);
  nvs_close(h);
  if (rc != ESP_OK || len != sizeof(s) || s.magic != MAGIC || s.schema != FRPC_CONFIG_SCHEMA ||
      s.payload_size != sizeof(FrpcConfig)) return false;
  return s.crc32 == crc32_(reinterpret_cast<const uint8_t *>(&s), offsetof(StoredConfig, crc32));
}

bool ConfigStore::write_slot_(uint8_t slot, const StoredConfig &s) {
  nvs_handle_t h;
  if (nvs_open("frpc_cfg", NVS_READWRITE, &h) != ESP_OK) return false;
  esp_err_t rc = nvs_set_blob(h, slot ? "slot_b" : "slot_a", &s, sizeof(s));
  if (rc == ESP_OK) rc = nvs_commit(h);
  nvs_close(h);
  return rc == ESP_OK;
}

bool ConfigStore::load_active(FrpcConfig &config, uint32_t &generation, std::string &error) {
  StoredConfig s{};
  if (read_slot_(active_slot_, s)) {
    config = s.config;
    generation = s.generation;
    return true;
  }
  uint8_t fallback = active_slot_ ^ 1U;
  if (read_slot_(fallback, s)) {
    active_slot_ = fallback;
    config = s.config;
    generation = s.generation;
    std::string ignored;
    commit(fallback, generation, ignored);
    return true;
  }
  defaults(config);
  generation = 0;
  uint8_t slot;
  if (!stage(config, generation, slot, error) || !commit(slot, generation, error)) return false;
  return true;
}

bool ConfigStore::stage(const FrpcConfig &config, uint32_t &generation, uint8_t &slot, std::string &error) {
  if (!validate(config, error)) return false;
  StoredConfig current{};
  uint32_t max_generation = generation;
  if (read_slot_(0, current) && current.generation > max_generation) max_generation = current.generation;
  if (read_slot_(1, current) && current.generation > max_generation) max_generation = current.generation;
  generation = max_generation + 1;
  slot = active_slot_ ^ 1U;
  StoredConfig s{};
  s.magic = MAGIC;
  s.schema = FRPC_CONFIG_SCHEMA;
  s.generation = generation;
  s.payload_size = sizeof(FrpcConfig);
  s.config = config;
  s.crc32 = crc32_(reinterpret_cast<const uint8_t *>(&s), offsetof(StoredConfig, crc32));
  if (!write_slot_(slot, s)) {
    error = "写入 NVS 候选槽失败";
    return false;
  }
  StoredConfig verify{};
  if (!read_slot_(slot, verify) || verify.generation != generation) {
    error = "NVS 候选槽回读校验失败";
    return false;
  }
  return true;
}

bool ConfigStore::commit(uint8_t slot, uint32_t generation, std::string &error) {
  StoredConfig s{};
  if (!read_slot_(slot, s) || s.generation != generation) {
    error = "候选配置不存在或代次不匹配";
    return false;
  }
  nvs_handle_t h;
  if (nvs_open("frpc_cfg", NVS_READWRITE, &h) != ESP_OK) { error = "打开 NVS 失败"; return false; }
  esp_err_t rc = nvs_set_u8(h, "active", slot);
  if (rc == ESP_OK) rc = nvs_set_u32(h, "last_good", generation);
  if (rc == ESP_OK) rc = nvs_commit(h);
  nvs_close(h);
  if (rc != ESP_OK) { error = "提交 NVS 活动槽失败"; return false; }
  active_slot_ = slot;
  return true;
}

bool ConfigStore::discard(uint8_t slot, std::string &error) {
  if (slot == active_slot_) { error = "拒绝删除活动配置"; return false; }
  nvs_handle_t h;
  if (nvs_open("frpc_cfg", NVS_READWRITE, &h) != ESP_OK) { error = "打开 NVS 失败"; return false; }
  esp_err_t rc = nvs_erase_key(h, slot ? "slot_b" : "slot_a");
  if (rc == ESP_ERR_NVS_NOT_FOUND) rc = ESP_OK;
  if (rc == ESP_OK) rc = nvs_commit(h);
  nvs_close(h);
  if (rc != ESP_OK) error = "清理候选配置失败";
  return rc == ESP_OK;
}

bool ConfigStore::validate(const FrpcConfig &c, std::string &error) {
  if (!c.enabled) return true;
  if (c.server_addr[0] == '\0' || c.server_port == 0) { error = "服务器地址和端口不能为空"; return false; }
  if (c.token[0] == '\0') { error = "Token 不能为空"; return false; }
  if (c.connect_timeout_s == 0 || c.heartbeat_timeout_s == 0) { error = "超时必须大于 0"; return false; }
  if (c.tcp_mux && c.tcp_mux_keepalive_s == 0) { error = "启用 TCPMux 时心跳间隔必须大于 0"; return false; }
  if (c.proxy_count == 0 || c.proxy_count > FRPC_MAX_PROXIES) { error = "代理数量必须为 1-4"; return false; }
  bool has_proxy = false;
  for (uint8_t i = 0; i < c.proxy_count; i++) {
    const auto &p = c.proxies[i];
    if (!p.enabled) continue;
    has_proxy = true;
    if (p.name[0] == '\0' || p.local_ip[0] == '\0' || p.local_port == 0 || p.remote_port == 0) {
      error = "启用的代理必须填写名称、本地地址、本地端口和远端端口";
      return false;
    }
  }
  if (!has_proxy) { error = "至少启用一个 TCP 代理"; return false; }
  return true;
}
}  // namespace esphome::frpc
