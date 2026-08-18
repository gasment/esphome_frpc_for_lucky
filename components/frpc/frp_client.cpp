#include "frp_client.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "esp_random.h"
#include "esphome/core/log.h"
#include "frpc_mem.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/md.h"
#include "mbedtls/pkcs5.h"
#include "mongoose.h"

namespace esphome::frpc {
static constexpr size_t MAX_MESSAGE = 16384;
// RISC-V chips (C series/H series/P4) have compact frames; Xtensa chips
// (ESP32/S2/S3) need more stack for the same lwIP/mbedTLS calls.
#if defined(CONFIG_IDF_TARGET_ARCH_RISCV)
static constexpr uint32_t WORK_TASK_STACK = 7168;
#else
static constexpr uint32_t WORK_TASK_STACK = 10240;
#endif

FrpClient::FrpClient() { mbedtls_aes_init(&encrypt_); mbedtls_aes_init(&decrypt_); }
FrpClient::~FrpClient() { mbedtls_aes_free(&encrypt_); mbedtls_aes_free(&decrypt_); }

std::string FrpClient::escape_(const char *s) {
  std::string out;
  for (; *s; s++) {
    switch (*s) { case '\\': out += "\\\\"; break; case '"': out += "\\\""; break; case '\n': out += "\\n"; break; case '\r': out += "\\r"; break; case '\t': out += "\\t"; break; default: if (static_cast<unsigned char>(*s) >= 0x20) out += *s; }
  }
  return out;
}

std::string FrpClient::auth_key_(const char *token, int64_t timestamp) {
  std::string input(token);
  input += std::to_string(timestamp);
  uint8_t digest[16]{};
  const auto *md = mbedtls_md_info_from_type(MBEDTLS_MD_MD5);
  mbedtls_md(md, reinterpret_cast<const unsigned char *>(input.data()), input.size(), digest);
  static const char hex[] = "0123456789abcdef";
  std::string out(32, '0');
  for (size_t i = 0; i < 16; i++) { out[i * 2] = hex[digest[i] >> 4]; out[i * 2 + 1] = hex[digest[i] & 15]; }
  return out;
}

std::string FrpClient::json_string_(const std::string &json, const char *path) {
  char *value = mg_json_get_str(mg_str_n(json.data(), json.size()), path);
  if (value == nullptr) return {};
  std::string result(value);
  mg_free(value);
  return result;
}
std::string FrpClient::json_error_(const std::string &json) { return json_string_(json, "$.error"); }

static const char *msg_type_name_(char t) {
  switch (t) {
    case 'o': return "Login";
    case '1': return "LoginResp";
    case 'p': return "NewProxy";
    case '2': return "NewProxyResp";
    case 'c': return "CloseProxy";
    case 'w': return "NewWorkConn";
    case 'r': return "ReqWorkConn";
    case 's': return "StartWorkConn";
    case 'v': return "NewVisitorConn";
    case '3': return "NewVisitorConnResp";
    case 'h': return "Ping";
    case '4': return "Pong";
    case 'u': return "UDPPacket";
    default: return "?";
  }
}

// frp 客户端配置约定：设置了用户名时，代理名显式为 “用户名.代理名”。
static std::string proxy_full_name_(const FrpcConfig &c, const ProxyConfig &p) {
  std::string name = p.name;
  if (c.user[0]) name = std::string(c.user) + "." + name;
  return name;
}

bool FrpClient::io_read_all_(uint8_t *data, size_t length, std::string &error) {
  return control_stream_ ? control_stream_->read_all(data, length, error) : transport_.read_all(data, length, error);
}

bool FrpClient::io_write_all_(const uint8_t *data, size_t length, std::string &error) {
  return control_stream_ ? control_stream_->write_all(data, length, error) : transport_.write_all(data, length, error);
}

bool FrpClient::send_plain_(char type, const std::string &json, std::string &error) {
  uint8_t header[9]{};
  header[0] = static_cast<uint8_t>(type);
  uint64_t n = json.size();
  for (int i = 8; i >= 1; i--) { header[i] = n & 0xff; n >>= 8; }
  return io_write_all_(header, sizeof(header), error) &&
         io_write_all_(reinterpret_cast<const uint8_t *>(json.data()), json.size(), error);
}

bool FrpClient::recv_plain_(char &type, std::string &json, std::string &error) {
  uint8_t header[9];
  if (!io_read_all_(header, sizeof(header), error)) return false;
  type = static_cast<char>(header[0]);
  uint64_t n = 0;
  for (int i = 1; i < 9; i++) n = (n << 8) | header[i];
  if (n > MAX_MESSAGE) { error = "FRP 消息超过大小限制"; return false; }
  json.resize(n);
  return n == 0 || io_read_all_(reinterpret_cast<uint8_t *>(json.data()), n, error);
}

bool FrpClient::send_encrypted_(char type, const std::string &json, std::string &error) {
  // frp 的 golib Writer 在第一次加密写入时先把随机 IV 明文发出，
  // 之后所有加密数据共享同一条 CFB 流。
  if (!enc_iv_sent_) {
    esp_fill_random(enc_fb_, sizeof(enc_fb_));
    enc_ks_used_ = 16;
    if (!io_write_all_(enc_fb_, sizeof(enc_fb_), error)) return false;
    enc_iv_sent_ = true;
  }
  std::vector<uint8_t> frame(9 + json.size());
  frame[0] = type;
  uint64_t n = json.size();
  for (int i = 8; i >= 1; i--) { frame[i] = n & 0xff; n >>= 8; }
  memcpy(frame.data() + 9, json.data(), json.size());
  cfb_crypt_(true, enc_fb_, enc_ks_, enc_ks_used_, frame.data(), frame.size());
  unsigned seq = static_cast<unsigned>(crypto_tx_count_++);
  if (type == 'h') {
    ESP_LOGD("frpc.crypto", "tx#%u Ping len=%u", seq, static_cast<unsigned>(json.size()));
  } else {
    ESP_LOGD("frpc.crypto", "tx#%u %s type=0x%02X len=%u ks_used=%u", seq, msg_type_name_(type),
             static_cast<unsigned>(type), static_cast<unsigned>(json.size()), static_cast<unsigned>(enc_ks_used_));
  }
  return io_write_all_(frame.data(), frame.size(), error);
}

bool FrpClient::recv_encrypted_(char &type, std::string &json, std::string &error) {
  // frp 的 golib Reader 在第一次加密读取时先消费对端的 16 字节 IV。
  if (!dec_iv_received_) {
    if (!io_read_all_(dec_fb_, sizeof(dec_fb_), error)) return false;
    dec_ks_used_ = 16;
    dec_iv_received_ = true;
    ESP_LOGD("frpc.crypto", "rx server IV=%02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X",
             static_cast<unsigned>(dec_fb_[0]), static_cast<unsigned>(dec_fb_[1]),
             static_cast<unsigned>(dec_fb_[2]), static_cast<unsigned>(dec_fb_[3]),
             static_cast<unsigned>(dec_fb_[4]), static_cast<unsigned>(dec_fb_[5]),
             static_cast<unsigned>(dec_fb_[6]), static_cast<unsigned>(dec_fb_[7]),
             static_cast<unsigned>(dec_fb_[8]), static_cast<unsigned>(dec_fb_[9]),
             static_cast<unsigned>(dec_fb_[10]), static_cast<unsigned>(dec_fb_[11]),
             static_cast<unsigned>(dec_fb_[12]), static_cast<unsigned>(dec_fb_[13]),
             static_cast<unsigned>(dec_fb_[14]), static_cast<unsigned>(dec_fb_[15]));
  }
  uint8_t header[9];
  if (!io_read_all_(header, sizeof(header), error)) return false;
  uint8_t raw_header[9];
  memcpy(raw_header, header, sizeof(raw_header));
  cfb_crypt_(false, dec_fb_, dec_ks_, dec_ks_used_, header, sizeof(header));
  type = static_cast<char>(header[0]);
  uint64_t n = 0;
  for (int i = 1; i < 9; i++) n = (n << 8) | header[i];
  unsigned seq = static_cast<unsigned>(crypto_rx_count_++);
  if (type == '4') {
    ESP_LOGD("frpc.crypto", "rx#%u Pong len=%u", seq, static_cast<unsigned>(n));
  } else if (type == 'r') {
    ESP_LOGV("frpc.crypto", "rx#%u ReqWorkConn len=%u", seq, static_cast<unsigned>(n));
  } else {
    ESP_LOGD("frpc.crypto",
             "rx#%u %s raw=%02X %02X %02X %02X %02X %02X %02X %02X %02X -> type=0x%02X len=%u ks_used=%u",
             seq, msg_type_name_(type), raw_header[0], raw_header[1], raw_header[2], raw_header[3],
             raw_header[4], raw_header[5], raw_header[6], raw_header[7], raw_header[8],
             static_cast<unsigned>(type), static_cast<unsigned>(n), static_cast<unsigned>(dec_ks_used_));
  }
  if (n > MAX_MESSAGE) {
    error = "加密 FRP 消息超过大小限制";
    return false;
  }
  std::vector<uint8_t> body(n);
  if (n && !io_read_all_(body.data(), n, error)) return false;
  if (n) {
    size_t shown = std::min<size_t>(n, 8);
    uint8_t raw_body[8]{};
    uint8_t dec_body[8]{};
    memcpy(raw_body, body.data(), shown);
    // body 必须始终参与解密以推进 CFB 状态；仅日志按消息类型跳过。
    cfb_crypt_(false, dec_fb_, dec_ks_, dec_ks_used_, body.data(), n);
    if (type != '4' && type != 'r') {
      memcpy(dec_body, body.data(), shown);
      ESP_LOGD("frpc.crypto", "rx body raw=%02X %02X %02X %02X %02X %02X %02X %02X dec=%02X %02X %02X %02X %02X %02X %02X %02X ks_used=%u",
               static_cast<unsigned>(raw_body[0]), static_cast<unsigned>(raw_body[1]),
               static_cast<unsigned>(raw_body[2]), static_cast<unsigned>(raw_body[3]),
               static_cast<unsigned>(raw_body[4]), static_cast<unsigned>(raw_body[5]),
               static_cast<unsigned>(raw_body[6]), static_cast<unsigned>(raw_body[7]),
               static_cast<unsigned>(dec_body[0]), static_cast<unsigned>(dec_body[1]),
               static_cast<unsigned>(dec_body[2]), static_cast<unsigned>(dec_body[3]),
               static_cast<unsigned>(dec_body[4]), static_cast<unsigned>(dec_body[5]),
               static_cast<unsigned>(dec_body[6]), static_cast<unsigned>(dec_body[7]),
               static_cast<unsigned>(dec_ks_used_));
    }
  }
  json.assign(reinterpret_cast<char *>(body.data()), body.size());
  return true;
}

// 手动标准 CFB-128（与 Go crypto/cipher 及标准 mbedTLS 软件实现一致）：
// 密钥流块 ks = E_K(反馈寄存器 fb)，反馈寄存器始终为最近 16 字节密文
// （加密方向取输出密文，解密方向取输入密文）。状态跨调用连续。
// 使用标准单块硬件 ECB，绕开 ESP-IDF 重定向的 DMA CFB 实现。
void FrpClient::cfb_crypt_(bool encrypt, uint8_t *fb, uint8_t *ks, size_t &ks_used, uint8_t *data, size_t length) {
  for (size_t i = 0; i < length; i++) {
    if (ks_used == 16) {
      mbedtls_aes_crypt_ecb(encrypt ? &encrypt_ : &decrypt_, MBEDTLS_AES_ENCRYPT, fb, ks);
      ks_used = 0;
    }
    uint8_t in = data[i];
    uint8_t out = in ^ ks[ks_used];
    data[i] = out;
    fb[ks_used] = encrypt ? out : in;
    ks_used++;
  }
}

bool FrpClient::init_crypto_(const char *token, std::string &error) {
  uint8_t key[16]{};
  static const uint8_t salt[] = {'f', 'r', 'p'};
  int rc = mbedtls_pkcs5_pbkdf2_hmac_ext(MBEDTLS_MD_SHA1,
      reinterpret_cast<const unsigned char *>(token), strlen(token), salt, sizeof(salt), 64, sizeof(key), key);
  if (rc != 0) { error = "生成 FRP 加密密钥失败"; return false; }
  // frp 0.66 不做独立的 IV 交换：双方 IV 分别随各自第一条加密消息的前缀收发，
  // 因此这里只初始化密钥和状态，IV 交给 send/recv_encrypted_ 惰性处理。
  enc_iv_sent_ = false;
  dec_iv_received_ = false;
  enc_ks_used_ = dec_ks_used_ = 16;
  memset(enc_fb_, 0, sizeof(enc_fb_));
  memset(enc_ks_, 0, sizeof(enc_ks_));
  memset(dec_fb_, 0, sizeof(dec_fb_));
  memset(dec_ks_, 0, sizeof(dec_ks_));
  mbedtls_aes_setkey_enc(&encrypt_, key, 128);
  mbedtls_aes_setkey_enc(&decrypt_, key, 128);
  return true;
}

bool FrpClient::login_(const FrpcConfig &c, std::string &error) {
  int64_t now = time(nullptr);
  if (now < 1700000000) { error = "系统时间未同步，无法生成 FRP Token 鉴权时间戳"; return false; }
  std::string json = "{\"version\":\"0.66.0\",\"hostname\":\"esphome\",\"os\":\"linux\",\"arch\":\"arm\",\"user\":\"" + escape_(c.user) +
      "\",\"privilege_key\":\"" + auth_key_(c.token, now) + "\",\"timestamp\":" + std::to_string(now) +
      ",\"run_id\":\"" + escape_(run_id_.c_str()) + "\",\"pool_count\":" + std::to_string(c.pool_count) + ",\"metas\":{}}";
  if (!send_plain_('o', json, error)) return false;
  char type; std::string response;
  if (!recv_plain_(type, response, error)) return false;
  if (type != '1') { error = "FRPS 返回了非 LoginResp 消息"; return false; }
  std::string server_error = json_error_(response);
  if (!server_error.empty()) { error = "FRPS 登录拒绝: " + server_error; return false; }
  run_id_ = json_string_(response, "$.run_id");
  if (run_id_.empty()) { error = "FRPS LoginResp 缺少 run_id"; return false; }
  ESP_LOGI("frpc.ctrl", "FRPS 登录成功 run_id=%s", run_id_.c_str());
  return init_crypto_(c.token, error);
}

bool FrpClient::register_proxies_(const FrpcConfig &c, std::string &error) {
  for (uint8_t i = 0; i < c.proxy_count; i++) {
    const auto &p = c.proxies[i];
    if (!p.enabled) continue;
    std::string full = proxy_full_name_(c, p);
    std::string json = "{\"proxy_name\":\"" + escape_(full.c_str()) + "\",\"proxy_type\":\"tcp\",\"use_encryption\":false,\"use_compression\":false,\"bandwidth_limit\":\"\",\"bandwidth_limit_mode\":\"client\",\"group\":\"\",\"group_key\":\"\",\"remote_port\":" + std::to_string(p.remote_port) + "}";
    if (!send_encrypted_('p', json, error)) return false;
    // pool_count > 0 时，服务端会在 NewProxyResp 之前先推送 poolCount 个
    // ReqWorkConn（连接池预分配），必须先把这些工作连接任务开起来，再继续
    // 等待本代理的 NewProxyResp。
    for (;;) {
      char type; std::string response;
      if (!recv_encrypted_(type, response, error)) return false;
      if (type == '2') {
        std::string server_error = json_error_(response);
        if (!server_error.empty()) { error = "FRPS 拒绝代理 " + full + ": " + server_error; return false; }
        ESP_LOGI("frpc.ctrl", "代理 [%s] 注册成功", full.c_str());
        break;
      }
      if (type == 'r') {
        auto *ctx = new WorkContext{c, run_id_, ca_cert_, mux_, use_psram_};
        if (xTaskCreate(work_task_, "frpc_work", WORK_TASK_STACK, ctx, 4, nullptr) != pdPASS) {
          delete ctx; error = "创建 FRPC 工作任务失败"; return false;
        }
        continue;
      }
      char hex[3];
      snprintf(hex, sizeof(hex), "%02X", static_cast<unsigned>(type) & 0xFF);
      error = "FRPS 返回了意外的加密消息类型 0x" + std::string(hex);
      return false;
    }
  }
  return true;
}

void FrpClient::work_task_(void *arg) {
  auto *ctx = static_cast<WorkContext *>(arg);
  std::string error;
  if (!run_work_(*ctx, error)) ESP_LOGW("frpc.work", "Work stream ended: %s", error.c_str());
  delete ctx;
  vTaskDelete(nullptr);
}

bool FrpClient::run_work_(WorkContext &ctx, std::string &error) {
  std::unique_ptr<FrpTransport> upstream;
  std::shared_ptr<YamuxStream> stream;
  if (ctx.config.tcp_mux) {
    if (!ctx.mux || !ctx.mux->running()) { error = "Yamux session 已关闭"; return false; }
    stream = ctx.mux->open_stream(error);
    if (!stream) return false;
  } else {
    upstream = std::make_unique<FrpTransport>();
    if (!upstream->connect(ctx.config, ctx.ca_cert.empty() ? nullptr : ctx.ca_cert.c_str(), error)) return false;
  }
  auto write_upstream = [&](const uint8_t *data, size_t length) {
    return stream ? stream->write_all(data, length, error) : upstream->write_all(data, length, error);
  };
  auto read_upstream = [&](uint8_t *data, size_t length) {
    return stream ? stream->read_all(data, length, error) : upstream->read_all(data, length, error);
  };

  int64_t now = time(nullptr);
  std::string key = ctx.config.scope_new_work_conns ? auth_key_(ctx.config.token, now) : "";
  std::string request = "{\"run_id\":\"" + escape_(ctx.run_id.c_str()) + "\",\"privilege_key\":\"" + key + "\",\"timestamp\":" + std::to_string(ctx.config.scope_new_work_conns ? now : 0) + "}";
  uint8_t header[9]{}; header[0] = 'w'; uint64_t size = request.size();
  for (int i = 8; i >= 1; i--) { header[i] = size & 0xff; size >>= 8; }
  if (!write_upstream(header, sizeof(header)) || !write_upstream(reinterpret_cast<const uint8_t *>(request.data()), request.size())) return false;
  uint8_t response_header[9];
  if (!read_upstream(response_header, sizeof(response_header)) || response_header[0] != 's') { error = "工作连接未收到 StartWorkConn"; return false; }
  uint64_t response_size = 0;
  for (int i = 1; i < 9; i++) response_size = (response_size << 8) | response_header[i];
  if (response_size > MAX_MESSAGE) { error = "StartWorkConn 消息过大"; return false; }
  std::vector<uint8_t> response(response_size);
  if (response_size && !read_upstream(response.data(), response.size())) return false;
  std::string response_json(reinterpret_cast<char *>(response.data()), response.size());
  std::string proxy_name = json_string_(response_json, "$.proxy_name");
  const ProxyConfig *proxy = nullptr;
  for (uint8_t i = 0; i < ctx.config.proxy_count; i++)
    if (proxy_name == proxy_full_name_(ctx.config, ctx.config.proxies[i])) { proxy = &ctx.config.proxies[i]; break; }
  if (proxy == nullptr) { error = "StartWorkConn 引用了未知代理"; return false; }

  addrinfo hints{}; hints.ai_socktype = SOCK_STREAM; hints.ai_family = AF_UNSPEC;
  char port[8]; snprintf(port, sizeof(port), "%u", static_cast<unsigned>(proxy->local_port));
  addrinfo *list = nullptr;
  if (getaddrinfo(proxy->local_ip, port, &hints, &list) != 0 || list == nullptr) { error = "解析本地服务地址失败"; return false; }
  int local = -1;
  for (auto *p = list; p; p = p->ai_next) {
    local = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (local >= 0 && ::connect(local, p->ai_addr, p->ai_addrlen) == 0) break;
    if (local >= 0) ::close(local);
    local = -1;
  }
  freeaddrinfo(list);
  if (local < 0) { error = "连接本地服务失败"; return false; }

  // 转发缓冲放堆上，避免增大工作任务栈（栈也是从堆分配的常驻开销）。
  static constexpr size_t RELAY_BUFFER = 8192;
  uint8_t *buf = frpc_alloc(RELAY_BUFFER, ctx.use_psram);
  ESP_LOGD("frpc.work", "work relay buffer in %s", ctx.use_psram ? "PSRAM" : "internal RAM");
  if (buf == nullptr) { error = "OOM"; ::close(local); if (stream) stream->close(); return false; }
  while (ctx.config.tcp_mux ? ctx.mux->running() : upstream->connected()) {
    fd_set rfds; FD_ZERO(&rfds); FD_SET(local, &rfds);
    int upstream_fd = stream ? -1 : upstream->fd();
    if (upstream_fd >= 0) FD_SET(upstream_fd, &rfds);
    int maxfd = std::max(local, upstream_fd); timeval tv{0, 100000};
    int rc = select(maxfd + 1, &rfds, nullptr, nullptr, &tv);
    if (rc < 0) break;
    if (FD_ISSET(local, &rfds)) {
      int n = recv(local, buf, RELAY_BUFFER, 0);
      if (n <= 0 || !write_upstream(buf, n)) break;
    }
    bool upstream_ready = stream ? stream->wait_readable(0) : (upstream_fd >= 0 && FD_ISSET(upstream_fd, &rfds));
    if (upstream_ready) {
      int n = stream ? stream->read_some(buf, RELAY_BUFFER, 0, error)
                     : upstream->read_some(buf, RELAY_BUFFER, error);
      if (n < 0) break;
      if (n > 0 && send(local, buf, n, 0) <= 0) break;
    }
  }
  shutdown(local, SHUT_RDWR); ::close(local);
  if (stream) stream->close();
  frpc_free(buf);
  return true;
}

bool FrpClient::control_loop_(const FrpcConfig &c, std::atomic<bool> &stop, std::string &error) {
  int64_t last_ping = 0, last_pong = time(nullptr);
  while (!stop.load()) {
    int64_t now = time(nullptr);
    int interval = c.heartbeat_interval_s < 0 ? c.tcp_mux_keepalive_s : c.heartbeat_interval_s;
    if (interval > 0 && now - last_ping >= interval) {
      std::string key = c.scope_heartbeats ? auth_key_(c.token, now) : "";
      std::string ping = "{\"privilege_key\":\"" + key + "\",\"timestamp\":" + std::to_string(c.scope_heartbeats ? now : 0) + "}";
      if (!send_encrypted_('h', ping, error)) return false;
      last_ping = now;
    }
    if (now - last_pong > c.heartbeat_timeout_s) { error = "FRPS 心跳超时"; return false; }
    if (control_stream_) {
      if (!control_stream_->wait_readable(250)) continue;
    } else {
      fd_set rfds; FD_ZERO(&rfds); FD_SET(transport_.fd(), &rfds); timeval tv{0, 250000};
      int rc = select(transport_.fd() + 1, &rfds, nullptr, nullptr, &tv);
      if (rc < 0) { error = "控制连接 select 失败"; return false; }
      if (rc == 0) continue;
    }
    char type; std::string json;
    if (!recv_encrypted_(type, json, error)) return false;
    if (type == '4') last_pong = now;
    else if (type == 'r') {
      auto *ctx = new WorkContext{c, run_id_, ca_cert_, mux_, use_psram_};
      if (xTaskCreate(work_task_, "frpc_work", WORK_TASK_STACK, ctx, 4, nullptr) != pdPASS) { delete ctx; error = "创建 FRPC 工作任务失败"; return false; }
    }
  }
  error = "配置切换";
  return false;
}

bool FrpClient::run(const FrpcConfig &c, const ReadyCallback &on_ready, std::atomic<bool> &stop, std::string &error) {
  bool connected = false;
  if (c.tcp_mux) {
    mux_ = std::make_shared<YamuxSession>();
    connected = mux_->connect(c, ca_cert_.empty() ? nullptr : ca_cert_.c_str(), use_psram_, error);
    if (connected) {
      control_stream_ = mux_->open_stream(error);
      connected = control_stream_ != nullptr;
    }
  } else {
    connected = transport_.connect(c, ca_cert_.empty() ? nullptr : ca_cert_.c_str(), error);
  }
  bool result = connected && login_(c, error) && register_proxies_(c, error) && on_ready(error) &&
                control_loop_(c, stop, error);
  if (control_stream_) control_stream_->close();
  if (mux_) mux_->close();
  control_stream_.reset();
  mux_.reset();
  return result;
}
}  // namespace esphome::frpc
