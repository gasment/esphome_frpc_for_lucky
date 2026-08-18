#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "frpc_config.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

namespace esphome::frpc {

class FrpTransport {
 public:
  struct VerifyCtx {
    mbedtls_x509_crt *ca;
  };
  FrpTransport();
  ~FrpTransport();
  bool connect(const FrpcConfig &config, const char *ca_cert, std::string &error);
  bool read_all(uint8_t *data, size_t length, std::string &error);
  int read_some(uint8_t *data, size_t length, std::string &error);
  bool write_all(const uint8_t *data, size_t length, std::string &error);
  void close();
  bool connected() const { return fd_ >= 0; }
  int fd() const { return fd_; }

 private:
  static int send_cb_(void *ctx, const unsigned char *buf, size_t len);
  static int recv_cb_(void *ctx, unsigned char *buf, size_t len);
  static int verify_cb_(void *ctx, mbedtls_x509_crt *crt, int depth, uint32_t *flags);
  bool tcp_connect_(const FrpcConfig &config, std::string &error);
  int fd_{-1};
  int last_socket_errno_{0};
  char peer_ip_[64]{};
  bool peer_closed_{false};
  bool first_tls_tx_logged_{false};
  bool first_tls_rx_logged_{false};
  bool tls_{false};
  mbedtls_ssl_context ssl_{};
  mbedtls_ssl_config ssl_config_{};
  mbedtls_entropy_context entropy_{};
  mbedtls_ctr_drbg_context ctr_drbg_{};
  mbedtls_x509_crt ca_{};
  VerifyCtx verify_ctx_{};
};

}  // namespace esphome::frpc
