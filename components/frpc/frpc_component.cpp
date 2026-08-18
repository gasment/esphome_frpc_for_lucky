#include "frpc_component.h"

#include <cinttypes>
#include <cstring>
#include <ctime>
#include <memory>

#include "esphome/core/log.h"
#include "frp_client.h"
#include "mongoose.h"
#include "nvs.h"

// Web UI page: source kept in frpc_web.html, embedded gzip-compressed by
// __init__.py codegen as FRPC_WEB_GZ / FRPC_WEB_GZ_SIZE. Declared at global
// scope to match the definitions emitted in main.cpp.
extern const uint8_t FRPC_WEB_GZ[];
extern const size_t FRPC_WEB_GZ_SIZE;

namespace esphome::frpc {
static const char *const TAG = "frpc";

void FrpcComponent::setup() {
  mutex_ = xSemaphoreCreateMutex();
  if (mutex_ == nullptr || !store_.begin()) { mark_failed(); return; }
  load_run_id_();
  load_ca_cert_();
  saved_run_id_ = run_id_;
  saved_ca_cert_ = ca_cert_;
  std::string error;
  if (!store_.load_active(active_config_, active_generation_, error)) { ESP_LOGE(TAG, "%s", error.c_str()); mark_failed(); return; }
  state_ = active_config_.enabled ? State::DISCONNECTED : State::DISABLED;
  status_message_ = active_config_.enabled ? "等待网络" : "FRPC 已禁用";
  if (xTaskCreate(web_task_entry_, "frpc_web", web_task_stack_, this, 3, nullptr) != pdPASS ||
      xTaskCreate(frpc_task_entry_, "frpc_ctrl", frpc_task_stack_, this, 4, &frpc_task_handle_) != pdPASS) {
    ESP_LOGE(TAG, "创建任务失败"); mark_failed();
  }
}

void FrpcComponent::load_run_id_() {
  nvs_handle_t h;
  if (nvs_open("frpc_cfg", NVS_READONLY, &h) != ESP_OK) return;
  char rid[40]{};
  size_t len = sizeof(rid);
  if (nvs_get_str(h, "run_id", rid, &len) == ESP_OK) run_id_ = rid;
  nvs_close(h);
}

void FrpcComponent::save_run_id_() {
  if (run_id_ == saved_run_id_) return;  // 未变化不重复写 NVS
  nvs_handle_t h;
  if (nvs_open("frpc_cfg", NVS_READWRITE, &h) != ESP_OK) return;
  nvs_set_str(h, "run_id", run_id_.c_str());
  nvs_commit(h);
  nvs_close(h);
  saved_run_id_ = run_id_;
}

void FrpcComponent::load_ca_cert_() {
  nvs_handle_t h;
  if (nvs_open("frpc_cfg", NVS_READONLY, &h) != ESP_OK) return;
  size_t len = 0;
  if (nvs_get_str(h, "ca_cert", nullptr, &len) == ESP_OK && len > 0) {
    std::string pem(len, '\0');
    if (nvs_get_str(h, "ca_cert", pem.data(), &len) == ESP_OK) {
      pem.resize(len > 0 ? len - 1 : 0);
      ca_cert_ = std::move(pem);
    }
  }
  nvs_close(h);
}

void FrpcComponent::save_ca_cert_() {
  if (ca_cert_ == saved_ca_cert_) return;  // 未变化不重复写 NVS
  nvs_handle_t h;
  if (nvs_open("frpc_cfg", NVS_READWRITE, &h) != ESP_OK) return;
  nvs_set_str(h, "ca_cert", ca_cert_.c_str());
  nvs_commit(h);
  nvs_close(h);
  saved_ca_cert_ = ca_cert_;
}

// 连接时长 text_sensor：按 Xd:Xh:Xm 输出，仅在值变化时发布。
void FrpcComponent::loop() {
  if (connection_duration_ == nullptr) return;
  uint32_t since = connected_since_.load();
  char buf[16];
  if (since > 0) {
    uint32_t sec = static_cast<uint32_t>(time(nullptr)) - since;
    uint32_t d = sec / 86400, h = (sec % 86400) / 3600, m = (sec % 3600) / 60;
    snprintf(buf, sizeof(buf), "%ud:%uh:%um", static_cast<unsigned>(d), static_cast<unsigned>(h),
             static_cast<unsigned>(m));
  } else {
    snprintf(buf, sizeof(buf), "--:--:--");
  }
  if (last_duration_str_ != buf) {
    last_duration_str_ = buf;
    connection_duration_->publish_state(buf);
  }
}

void FrpcComponent::dump_config() {
  ESP_LOGCONFIG(TAG, "FRPC external component:");
  ESP_LOGCONFIG(TAG, "  Mongoose Web port: %u", static_cast<unsigned>(web_port_));
  ESP_LOGCONFIG(TAG, "  NVS generation: %" PRIu32, active_generation_);
  ESP_LOGCONFIG(TAG, "  FRPC enabled: %s", YESNO(active_config_.enabled));
}

void FrpcComponent::on_shutdown() { shutting_down_ = true; stop_session_ = true; if (frpc_task_handle_) xTaskNotifyGive(frpc_task_handle_); }
void FrpcComponent::web_task_entry_(void *arg) { static_cast<FrpcComponent *>(arg)->web_task_(); vTaskDelete(nullptr); }
void FrpcComponent::frpc_task_entry_(void *arg) { static_cast<FrpcComponent *>(arg)->frpc_task_(); vTaskDelete(nullptr); }

void FrpcComponent::web_task_() {
  mg_mgr mgr; mg_mgr_init(&mgr);
  char url[40]; snprintf(url, sizeof(url), "http://0.0.0.0:%u", web_port_);
  if (mg_http_listen(&mgr, url, mongoose_event_, this) == nullptr) ESP_LOGE(TAG, "Mongoose listen %s failed", url);
  while (!shutting_down_) mg_mgr_poll(&mgr, 100);
  mg_mgr_free(&mgr);
}
void FrpcComponent::mongoose_event_(mg_connection *c, int ev, void *data) {
  if (ev == MG_EV_HTTP_MSG && c->fn_data != nullptr)
    static_cast<FrpcComponent *>(c->fn_data)->handle_http_(c, static_cast<mg_http_message *>(data));
}

bool FrpcComponent::authorized_(mg_http_message *hm) const {
  char user[96]{}, password[160]{};
  mg_http_creds(hm, user, sizeof(user), password, sizeof(password));
  return web_username_ == user && web_password_ == password;
}

static void json_str_(mg_str body, const char *path, char *dest, size_t size, bool preserve_empty = false) {
  char *v = mg_json_get_str(body, path);
  if (v) { if (*v || !preserve_empty) { strncpy(dest, v, size - 1); dest[size - 1] = 0; } mg_free(v); }
}
static void json_bool_(mg_str body, const char *path, bool &value) { bool v; if (mg_json_get_bool(body, path, &v)) value = v; }
template<typename T> static void json_num_(mg_str body, const char *path, T &value) { double v; if (mg_json_get_num(body, path, &v)) value = static_cast<T>(v); }

void FrpcComponent::handle_http_(mg_connection *c, mg_http_message *hm) {
  // 主页面始终返回，由前端根据 API 的 401 决定显示登录层还是管理界面。
  if (mg_match(hm->uri, mg_str("/"), nullptr)) {
    // Serve the gzip-compressed page; the browser decompresses transparently.
    mg_iobuf_resize(&c->send, FRPC_WEB_GZ_SIZE + 160);
    mg_printf(c,
              "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
              "Content-Encoding: gzip\r\nContent-Length: %u\r\n"
              "Cache-Control: no-store\r\n\r\n",
              static_cast<unsigned>(FRPC_WEB_GZ_SIZE));
    mg_send(c, FRPC_WEB_GZ, FRPC_WEB_GZ_SIZE);
    c->is_resp = 0;  // Keep the connection reusable for the browser's follow-up requests
    return;
  }
  bool auth = authorized_(hm);
  bool is_login = mg_match(hm->uri, mg_str("/api/login"), nullptr) && mg_match(hm->method, mg_str("POST"), nullptr);
  if (!auth && !is_login) {
    if (mg_match(hm->uri, mg_str("/api/"), nullptr)) {
      mg_http_reply(c, 401, "Content-Type: application/json\r\n", "{\"ok\":false,\"message\":\"未授权\"}");
    } else {
      mg_http_reply(c, 401, "", "Unauthorized");
    }
    return;
  }
  if (is_login) {
    char user[96]{}, password[160]{};
    json_str_(hm->body, "$.username", user, sizeof(user));
    json_str_(hm->body, "$.password", password, sizeof(password));
    if (web_username_ == user && web_password_ == password) {
      auto cfg = config_json_();
      mg_http_reply(c, 200, "Content-Type: application/json\r\nCache-Control: no-store\r\n",
                    "{\"ok\":true,\"config\":%s}", cfg.c_str());
    } else
      mg_http_reply(c, 401, "Content-Type: application/json\r\n", "{\"ok\":false,\"message\":\"用户名或密码错误\"}");
    return;
  }
  if (mg_match(hm->uri, mg_str("/api/config"), nullptr) && mg_match(hm->method, mg_str("GET"), nullptr)) {
    auto body = config_json_(); mg_http_reply(c, 200, "Content-Type: application/json\r\nCache-Control: no-store\r\n", "%s", body.c_str());
  } else if (mg_match(hm->uri, mg_str("/api/status"), nullptr) && mg_match(hm->method, mg_str("GET"), nullptr)) {
    auto body = status_json_(); mg_http_reply(c, 200, "Content-Type: application/json\r\nCache-Control: no-store\r\n", "%s", body.c_str());
  } else if (mg_match(hm->uri, mg_str("/api/apply"), nullptr) && mg_match(hm->method, mg_str("POST"), nullptr)) {
    auto candidate = std::make_unique<FrpcConfig>();
    std::string error;
    if (!parse_candidate_(hm, *candidate, error) || !submit_candidate_(*candidate, error))
      mg_http_reply(c, 400, "Content-Type: application/json\r\n", "{\"ok\":false,\"message\":%m}", MG_ESC(error.c_str()));
    else mg_http_reply(c, 202, "Content-Type: application/json\r\n", "{\"ok\":true,\"message\":\"候选配置已提交，正在验证\"}");
  } else mg_http_reply(c, 404, "", "Not found\n");
}

bool FrpcComponent::parse_candidate_(mg_http_message *hm, FrpcConfig &c, std::string &error) {
  auto b = hm->body;
  char *ca = mg_json_get_str(b, "$.ca_cert");
  xSemaphoreTake(mutex_, portMAX_DELAY);
  c = active_config_;
  pending_ca_cert_ = ca_cert_;  // 默认保持当前证书
  if (ca != nullptr && *ca != '\0') {
    pending_ca_cert_ = ca;
    ESP_LOGD(TAG, "收到 CA 证书 %u 字节，开头: %.60s", static_cast<unsigned>(strlen(ca)), ca);
  }
  xSemaphoreGive(mutex_);
  mg_free(ca);
  json_bool_(b, "$.enabled", c.enabled); json_str_(b, "$.server_addr", c.server_addr, sizeof(c.server_addr));
  json_num_(b, "$.server_port", c.server_port); json_str_(b, "$.user", c.user, sizeof(c.user));
  json_str_(b, "$.token", c.token, sizeof(c.token), true);
  json_bool_(b, "$.scope_heartbeats", c.scope_heartbeats); json_bool_(b, "$.scope_new_work_conns", c.scope_new_work_conns);
  json_num_(b, "$.connect_timeout_s", c.connect_timeout_s); json_num_(b, "$.tcp_keepalive_s", c.tcp_keepalive_s);
  json_num_(b, "$.pool_count", c.pool_count); json_bool_(b, "$.tcp_mux", c.tcp_mux);
  json_num_(b, "$.tcp_mux_keepalive_s", c.tcp_mux_keepalive_s); json_num_(b, "$.heartbeat_interval_s", c.heartbeat_interval_s);
  json_num_(b, "$.heartbeat_timeout_s", c.heartbeat_timeout_s); json_bool_(b, "$.tls_enable", c.tls_enable);
  json_bool_(b, "$.disable_custom_tls_first_byte", c.disable_custom_tls_first_byte); json_bool_(b, "$.tls_skip_verify", c.tls_skip_verify);
  json_str_(b, "$.tls_server_name", c.tls_server_name, sizeof(c.tls_server_name));
  c.proxy_count = 4;
  for (uint8_t i = 0; i < 4; i++) {
    auto &p = c.proxies[i];
    std::string pre = "$.proxy" + std::to_string(i) + "_";
    json_bool_(b, (pre + "enabled").c_str(), p.enabled);
    json_str_(b, (pre + "name").c_str(), p.name, sizeof(p.name));
    json_str_(b, (pre + "local_ip").c_str(), p.local_ip, sizeof(p.local_ip));
    json_num_(b, (pre + "local_port").c_str(), p.local_port);
    json_num_(b, (pre + "remote_port").c_str(), p.remote_port);
  }
  return ConfigStore::validate(c, error);
}

bool FrpcComponent::submit_candidate_(const FrpcConfig &candidate, std::string &error) {
  xSemaphoreTake(mutex_, portMAX_DELAY);
  if (has_pending_ || state_ == State::APPLYING) { xSemaphoreGive(mutex_); error = "已有配置正在验证，请稍候"; return false; }
  uint32_t generation = active_generation_; uint8_t slot;
  if (!store_.stage(candidate, generation, slot, error)) { xSemaphoreGive(mutex_); return false; }
  pending_config_ = candidate; pending_generation_ = generation; pending_slot_ = slot; has_pending_ = true;
  state_ = State::APPLYING; status_message_ = "正在验证候选配置"; stop_session_ = true;
  xSemaphoreGive(mutex_);
  ESP_LOGI(TAG, "Staged candidate generation %" PRIu32 " in NVS slot %c; reconnect requested", generation,
           slot == 0 ? 'A' : 'B');
  if (frpc_task_handle_) xTaskNotifyGive(frpc_task_handle_);
  return true;
}

const char *FrpcComponent::state_name_(State s) {
  switch (s) { case State::DISABLED:return "disabled"; case State::DISCONNECTED:return "disconnected"; case State::CONNECTING:return "connecting"; case State::CONNECTED:return "connected"; case State::APPLYING:return "applying"; case State::ROLLED_BACK:return "rolled_back"; default:return "error"; }
}
void FrpcComponent::set_status_(State state, const std::string &message) { xSemaphoreTake(mutex_, portMAX_DELAY); state_ = state; status_message_ = message; xSemaphoreGive(mutex_); }

std::string FrpcComponent::status_json_() {
  xSemaphoreTake(mutex_, portMAX_DELAY); auto state = state_; auto message = status_message_; auto gen = active_generation_; xSemaphoreGive(mutex_);
  char *escaped = mg_mprintf("%m", MG_ESC(message.c_str()));
  std::string out = "{\"state\":\"" + std::string(state_name_(state)) + "\",\"message\":" + escaped + ",\"generation\":" +
                    std::to_string(gen) + "}";
  mg_free(escaped); return out;
}

std::string FrpcComponent::config_json_() {
  xSemaphoreTake(mutex_, portMAX_DELAY);
  const FrpcConfig &c = active_config_;
  bool ca_cert_set = !ca_cert_.empty();
  char *server = mg_mprintf("%m", MG_ESC(c.server_addr)), *user = mg_mprintf("%m", MG_ESC(c.user));
  char *sni = mg_mprintf("%m", MG_ESC(c.tls_server_name));
  std::string out = "{\"enabled\":" + std::string(c.enabled?"true":"false") + ",\"server_addr\":" + server + ",\"server_port\":" + std::to_string(c.server_port) +
    ",\"user\":" + user + ",\"token_set\":" + (c.token[0]?"true":"false") + ",\"scope_heartbeats\":" + (c.scope_heartbeats?"true":"false") +
    ",\"scope_new_work_conns\":" + (c.scope_new_work_conns?"true":"false") + ",\"connect_timeout_s\":" + std::to_string(c.connect_timeout_s) +
    ",\"tcp_keepalive_s\":" + std::to_string(c.tcp_keepalive_s) + ",\"pool_count\":" + std::to_string(c.pool_count) + ",\"tcp_mux\":" + (c.tcp_mux?"true":"false") +
    ",\"tcp_mux_keepalive_s\":" + std::to_string(c.tcp_mux_keepalive_s) + ",\"heartbeat_interval_s\":" + std::to_string(c.heartbeat_interval_s) +
    ",\"heartbeat_timeout_s\":" + std::to_string(c.heartbeat_timeout_s) + ",\"tls_enable\":" + (c.tls_enable?"true":"false") +
    ",\"disable_custom_tls_first_byte\":" + (c.disable_custom_tls_first_byte?"true":"false") + ",\"tls_skip_verify\":" + (c.tls_skip_verify?"true":"false") +
    ",\"tls_server_name\":" + sni + ",\"ca_cert_set\":" + (ca_cert_set ? "true" : "false");
  for (uint8_t i = 0; i < 4; i++) {
    const auto &p = c.proxies[i];
    char *pn = mg_mprintf("%m", MG_ESC(p.name)), *lip = mg_mprintf("%m", MG_ESC(p.local_ip));
    std::string pre = "\"proxy" + std::to_string(i) + "_";
    out += "," + pre + "enabled\":" + (p.enabled?"true":"false") + "," + pre + "name\":" + pn + "," + pre + "local_ip\":" + lip +
           "," + pre + "local_port\":" + std::to_string(p.local_port) + "," + pre + "remote_port\":" + std::to_string(p.remote_port);
    mg_free(pn); mg_free(lip);
  }
  out += "}";
  mg_free(server); mg_free(user); mg_free(sni);
  xSemaphoreGive(mutex_);
  return out;
}

void FrpcComponent::frpc_task_() {
  while (!shutting_down_) {
    FrpcConfig config; bool candidate; uint32_t generation; uint8_t slot;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    candidate = has_pending_; config = candidate ? pending_config_ : active_config_; generation = pending_generation_; slot = pending_slot_;
    xSemaphoreGive(mutex_);
    stop_session_ = false;
    if (!config.enabled) {
      connected_since_ = 0;
      if (connection_status_) connection_status_->publish_state(false);
      if (candidate) {
        std::string error; xSemaphoreTake(mutex_, portMAX_DELAY);
        if (store_.commit(slot, generation, error)) { active_config_ = config; active_generation_ = generation; has_pending_ = false; state_ = State::DISABLED; status_message_ = "新配置已提交，FRPC 已禁用"; }
        else { store_.discard(slot, error); has_pending_ = false; state_ = State::ROLLED_BACK; status_message_ = error; }
        xSemaphoreGive(mutex_);
      }
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000)); continue;
    }
    set_status_(candidate ? State::APPLYING : State::CONNECTING, candidate ? "候选配置正在登录并注册代理" : "正在连接 FRPS");
    ESP_LOGI(TAG, "%s FRPS %s:%u", candidate ? "Validating candidate against" : "Connecting to",
             config.server_addr, static_cast<unsigned>(config.server_port));
    // FrpClient 内含 mbedTLS 上下文（TLS 配置、熵源、SSL 上下文等），体积较大，
    // 放到堆上避免占用 frpc 任务栈。
    std::unique_ptr<FrpClient> client(new FrpClient());
    client->set_run_id(run_id_);
    // 候选验证时使用刚提交的证书，正式运行时使用已生效的证书。
    std::string ca_cert;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    ca_cert = candidate ? pending_ca_cert_ : ca_cert_;
    xSemaphoreGive(mutex_);
    client->set_ca_cert(ca_cert);
    client->set_use_psram(use_psram_);
    std::string error;
    bool ready = false;
    client->run(config, [&](std::string &commit_error) {
      ready = true;
      run_id_ = client->run_id();
      save_run_id_();
      if (!candidate) {
        ESP_LOGI(TAG, "FRPS 连接成功：%s:%u，代理已注册", config.server_addr, static_cast<unsigned>(config.server_port));
        set_status_(State::CONNECTED, "FRPS 已连接，代理已注册");
        connected_since_ = static_cast<uint32_t>(time(nullptr));
        if (connection_status_) connection_status_->publish_state(true);
        return true;
      }
      xSemaphoreTake(mutex_, portMAX_DELAY);
      bool ok = store_.commit(slot, generation, commit_error);
      if (ok) {
        active_config_ = config; active_generation_ = generation; has_pending_ = false;
        ca_cert_ = pending_ca_cert_; save_ca_cert_();
        state_ = State::CONNECTED; status_message_ = "应用成功：新配置已验证并正式生效";
        ESP_LOGI(TAG, "Candidate generation %" PRIu32 " committed", generation);
        connected_since_ = static_cast<uint32_t>(time(nullptr));
        if (connection_status_) connection_status_->publish_state(true);
      }
      xSemaphoreGive(mutex_);
      return ok;
    }, stop_session_, error);
    if (shutting_down_) break;
    connected_since_ = 0;  // 会话结束，重置连接时长
    if (connection_status_) connection_status_->publish_state(false);
    if (candidate && !ready) {
      xSemaphoreTake(mutex_, portMAX_DELAY); std::string discard_error; store_.discard(slot, discard_error); has_pending_ = false;
      state_ = State::ROLLED_BACK; status_message_ = "应用失败：" + error; xSemaphoreGive(mutex_);
      ESP_LOGW(TAG, "Candidate generation %" PRIu32 " failed and was rolled back: %s", generation, error.c_str());
      vTaskDelay(pdMS_TO_TICKS(1500));
    } else if (!stop_session_) {
      if (ready) {
        ESP_LOGW(TAG, "FRPS 连接断开：%s", error.c_str());
        set_status_(State::DISCONNECTED, "连接中断: " + error + "；5 秒后重试");
      } else {
        ESP_LOGE(TAG, "连接 FRPS 失败：%s", error.c_str());
        set_status_(State::DISCONNECTED, "连接失败: " + error + "；5 秒后重试");
      }
      vTaskDelay(pdMS_TO_TICKS(5000));
    }
  }
}
}  // namespace esphome::frpc
