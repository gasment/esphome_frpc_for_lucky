#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "frp_transport.h"
#include "yamux.h"
#include "mbedtls/aes.h"

namespace esphome::frpc {

class FrpClient {
 public:
  using ReadyCallback = std::function<bool(std::string &)>;
  FrpClient();
  ~FrpClient();
  bool run(const FrpcConfig &config, const ReadyCallback &on_ready, std::atomic<bool> &stop, std::string &error);
  // frp 登录时复用上次的 run_id：服务端会等待旧控制连接清理完毕再放行，
  // 避免重连/重启时同名代理 “already exists” 冲突。
  void set_run_id(const std::string &rid) { run_id_ = rid; }
  const std::string &run_id() const { return run_id_; }
  // 自定义 CA/服务器证书（PEM），用于不跳过证书验证时信任自签服务器。
  void set_ca_cert(const std::string &pem) { ca_cert_ = pem; }
  void set_use_psram(bool value) { use_psram_ = value; }

 private:
  struct WorkContext {
    FrpcConfig config;
    std::string run_id;
    std::string ca_cert;
    std::shared_ptr<YamuxSession> mux;
    bool use_psram{false};
  };
  bool login_(const FrpcConfig &config, std::string &error);
  bool register_proxies_(const FrpcConfig &config, std::string &error);
  bool control_loop_(const FrpcConfig &config, std::atomic<bool> &stop, std::string &error);
  bool send_plain_(char type, const std::string &json, std::string &error);
  bool recv_plain_(char &type, std::string &json, std::string &error);
  bool send_encrypted_(char type, const std::string &json, std::string &error);
  bool recv_encrypted_(char &type, std::string &json, std::string &error);
  bool init_crypto_(const char *token, std::string &error);
  bool io_read_all_(uint8_t *data, size_t length, std::string &error);
  bool io_write_all_(const uint8_t *data, size_t length, std::string &error);
  static void work_task_(void *arg);
  static bool run_work_(WorkContext &ctx, std::string &error);
  static std::string auth_key_(const char *token, int64_t timestamp);
  static std::string escape_(const char *value);
  static std::string json_string_(const std::string &json, const char *path);
  static std::string json_error_(const std::string &json);

  FrpTransport transport_;
  std::shared_ptr<YamuxSession> mux_;
  std::shared_ptr<YamuxStream> control_stream_;
  mbedtls_aes_context encrypt_{};
  mbedtls_aes_context decrypt_{};
  // ESP-IDF 在 ESP32-C3 上把 mbedtls_aes_crypt_cfb128 重定向到硬件 DMA 版
  // esp_aes_crypt_cfb128，其跨调用/部分块反馈与标准 CFB 不一致（实测第 16 字节
  // 起密钥流错位）。因此这里用标准单块硬件 ECB 手写标准 CFB-128，语义与 Go
  // crypto/cipher 完全一致（已用真实 frps 抓包验证）。
  void cfb_crypt_(bool encrypt, uint8_t *fb, uint8_t *ks, size_t &ks_used, uint8_t *data, size_t length);
  size_t enc_ks_used_{16};
  uint8_t enc_fb_[16]{};  // 发送反馈寄存器（初始为随机 IV，随后为最近 16 字节密文）
  uint8_t enc_ks_[16]{};  // 当前密钥流块
  // frp 0.66 的 golib 加密把各自 16 字节 IV 作为第一条加密消息的前缀发送，
  // 这里用标志位记录双方 IV 是否已经随消息交换过。
  bool enc_iv_sent_{false};
  size_t dec_ks_used_{16};
  uint8_t dec_fb_[16]{};  // 接收反馈寄存器（初始为服务端 IV，随后为最近 16 字节密文）
  uint8_t dec_ks_[16]{};  // 当前密钥流块
  bool dec_iv_received_{false};
  uint32_t crypto_tx_count_{0};
  uint32_t crypto_rx_count_{0};
  std::string run_id_;
  std::string ca_cert_;
  bool use_psram_{false};
};

}  // namespace esphome::frpc
