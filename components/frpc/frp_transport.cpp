#include "frp_transport.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <unistd.h>

#include "esp_crt_bundle.h"
#include "esphome/core/log.h"
#include "lwip/tcp.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"

namespace esphome::frpc {
static const char *const TAG = "frpc.transport";

// Go 1.24 (used by FRP 0.66) prefers RSA-PSS for an RSA server
// certificate.  ESP-IDF's default mbedTLS signature list can omit RSA-PSS
// even when PKCS#1 v2.1 support is compiled in.  TLS 1.3 does not permit the
// legacy rsa_pkcs1_* schemes for CertificateVerify, so advertise the Go
// compatible order explicitly.  The list must outlive ssl_config_.
static const uint16_t FRP_TLS_SIGNATURE_ALGORITHMS[] = {
    MBEDTLS_TLS1_3_SIG_RSA_PSS_RSAE_SHA256,
    MBEDTLS_TLS1_3_SIG_ECDSA_SECP256R1_SHA256,
    MBEDTLS_TLS1_3_SIG_RSA_PSS_RSAE_SHA384,
    MBEDTLS_TLS1_3_SIG_RSA_PSS_RSAE_SHA512,
    MBEDTLS_TLS1_3_SIG_RSA_PKCS1_SHA256,
    MBEDTLS_TLS1_3_SIG_RSA_PKCS1_SHA384,
    MBEDTLS_TLS1_3_SIG_RSA_PKCS1_SHA512,
    MBEDTLS_TLS1_3_SIG_ECDSA_SECP384R1_SHA384,
    MBEDTLS_TLS1_3_SIG_ECDSA_SECP521R1_SHA512,
    MBEDTLS_TLS1_3_SIG_NONE,
};

static std::string tls_error_(const char *prefix, int rc) {
  if (rc == MBEDTLS_ERR_NET_RECV_FAILED) return std::string(prefix) + ": socket receive failed";
  if (rc == MBEDTLS_ERR_NET_SEND_FAILED) return std::string(prefix) + ": socket send failed";
  if (rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return std::string(prefix) + ": peer closed connection";
  char buf[128];
  mbedtls_strerror(rc, buf, sizeof(buf));
  return std::string(prefix) + ": " + buf;
}

FrpTransport::FrpTransport() {
  mbedtls_ssl_init(&ssl_);
  mbedtls_ssl_config_init(&ssl_config_);
  mbedtls_entropy_init(&entropy_);
  mbedtls_ctr_drbg_init(&ctr_drbg_);
  mbedtls_x509_crt_init(&ca_);
}

FrpTransport::~FrpTransport() {
  close();
  mbedtls_ssl_free(&ssl_);
  mbedtls_ssl_config_free(&ssl_config_);
  mbedtls_ctr_drbg_free(&ctr_drbg_);
  mbedtls_entropy_free(&entropy_);
  mbedtls_x509_crt_free(&ca_);
}

bool FrpTransport::tcp_connect_(const FrpcConfig &c, std::string &error) {
  struct addrinfo hints{};
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = AF_UNSPEC;
  char port[8];
  snprintf(port, sizeof(port), "%u", c.server_port);
  struct addrinfo *list = nullptr;
  int rc = getaddrinfo(c.server_addr, port, &hints, &list);
  if (rc != 0 || list == nullptr) { error = "DNS 解析服务器失败"; return false; }
  for (auto *p = list; p != nullptr; p = p->ai_next) {
    fd_ = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (fd_ < 0) continue;
    int flags = fcntl(fd_, F_GETFL, 0);
    fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
    rc = ::connect(fd_, p->ai_addr, p->ai_addrlen);
    bool connected = rc == 0;
    if (rc < 0 && errno == EINPROGRESS) {
      fd_set wfds;
      FD_ZERO(&wfds); FD_SET(fd_, &wfds);
      timeval tv{static_cast<long>(c.connect_timeout_s), 0};
      rc = select(fd_ + 1, nullptr, &wfds, nullptr, &tv);
      if (rc > 0) {
        int e = 0; socklen_t n = sizeof(e);
        if (getsockopt(fd_, SOL_SOCKET, SO_ERROR, &e, &n) == 0 && e == 0) connected = true;
        else { if (e != 0) errno = e; connected = false; }
      } else if (rc == 0) {
        errno = ETIMEDOUT;
      }
    }
    if (connected) {
      peer_ip_[0] = '\0';
      if (p->ai_family == AF_INET)
        inet_ntop(AF_INET, &reinterpret_cast<struct sockaddr_in *>(p->ai_addr)->sin_addr, peer_ip_, sizeof(peer_ip_));
      fcntl(fd_, F_SETFL, flags & ~O_NONBLOCK);
      timeval timeout{static_cast<long>(c.connect_timeout_s), 0};
      setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
      setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
      int one = 1;
      setsockopt(fd_, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
      int idle = static_cast<int>(c.tcp_keepalive_s);
      int interval = idle > 30 ? 30 : (idle > 0 ? idle : 1);
      int count = 3;
      setsockopt(fd_, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
      setsockopt(fd_, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
      setsockopt(fd_, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
      freeaddrinfo(list);
      return true;
    }
    ::close(fd_); fd_ = -1;
  }
  freeaddrinfo(list);
  error = std::string("连接服务器失败: ") + strerror(errno);
  return false;
}

int FrpTransport::send_cb_(void *ctx, const unsigned char *buf, size_t len) {
  auto *self = static_cast<FrpTransport *>(ctx);
  if (!self->first_tls_tx_logged_ && len > 0) {
    self->first_tls_tx_logged_ = true;
    ESP_LOGD(TAG, "TLS first TX: %02X %02X %02X %02X %02X, len=%u", static_cast<unsigned>(buf[0]),
             static_cast<unsigned>(len > 1 ? buf[1] : 0), static_cast<unsigned>(len > 2 ? buf[2] : 0),
             static_cast<unsigned>(len > 3 ? buf[3] : 0), static_cast<unsigned>(len > 4 ? buf[4] : 0),
             static_cast<unsigned>(len));
  }
  int n = ::send(self->fd_, buf, len, 0);
  if (n >= 0) return n;
  self->last_socket_errno_ = errno;
  return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
}

int FrpTransport::recv_cb_(void *ctx, unsigned char *buf, size_t len) {
  auto *self = static_cast<FrpTransport *>(ctx);
  int n = ::recv(self->fd_, buf, len, 0);
  if (n > 0) {
    if (!self->first_tls_rx_logged_) {
      self->first_tls_rx_logged_ = true;
      ESP_LOGD(TAG, "TLS first RX record: %02X %02X %02X, len=%d", static_cast<unsigned>(buf[0]),
               static_cast<unsigned>(n > 1 ? buf[1] : 0), static_cast<unsigned>(n > 2 ? buf[2] : 0), n);
    }
    return n;
  }
  if (n == 0) { self->peer_closed_ = true; return MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY; }
  self->last_socket_errno_ = errno;
  return (errno == EAGAIN || errno == EWOULDBLOCK) ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_NET_RECV_FAILED;
}

// 证书固定（pinning）：lucky 的 frp 服务端证书（CN=Lucky）不是标准 CA 签发的，
// 且服务器只下发叶子证书、不发送 CA。这里在验证回调中比较服务器下发的证书
// 与用户配置的证书（DER 完全一致即信任），同时清除 hostname=IP 带来的名称不匹配。
int FrpTransport::verify_cb_(void *ctx, mbedtls_x509_crt *crt, int depth, uint32_t *flags) {
  auto *v = static_cast<VerifyCtx *>(ctx);
  *flags &= ~(uint32_t) MBEDTLS_X509_BADCERT_CN_MISMATCH;
  if (depth != 0 || v == nullptr || v->ca == nullptr) return 0;
  for (const mbedtls_x509_crt *anchor = v->ca; anchor != nullptr; anchor = anchor->next) {
    if (crt->raw.len == anchor->raw.len && memcmp(crt->raw.p, anchor->raw.p, crt->raw.len) == 0) {
      *flags = 0;
      ESP_LOGI(TAG, "证书固定匹配成功，信任服务器证书");
      return 0;
    }
  }
  ESP_LOGW(TAG, "证书固定不匹配：服务器证书与配置的证书不一致（请填入服务器实际下发的证书）");
  *flags |= MBEDTLS_X509_BADCERT_NOT_TRUSTED;
  return 0;
}

bool FrpTransport::connect(const FrpcConfig &c, const char *ca_cert, std::string &error) {
  close();
  last_socket_errno_ = 0;
  peer_closed_ = false;
  first_tls_tx_logged_ = false;
  first_tls_rx_logged_ = false;
  ESP_LOGI(TAG, "Connecting to %s:%u (TLS=%s, custom first byte=%s, verify=%s)", c.server_addr,
           static_cast<unsigned>(c.server_port), YESNO(c.tls_enable),
           YESNO(c.tls_enable && !c.disable_custom_tls_first_byte), YESNO(!c.tls_skip_verify));
#if defined(MBEDTLS_SSL_PROTO_TLS1_3)
  ESP_LOGD(TAG, "TLS capabilities: TLS 1.2 + TLS 1.3");
#else
  ESP_LOGD(TAG, "TLS capabilities: TLS 1.2 only");
#endif
  if (!tcp_connect_(c, error)) return false;
  ESP_LOGD(TAG, "TCP connection established");
  if (!c.tls_enable) return true;
  if (!c.disable_custom_tls_first_byte) {
    const uint8_t magic = 0x17;
    if (::send(fd_, &magic, 1, 0) != 1) { error = "发送 FRP TLS 首字节失败"; ESP_LOGE(TAG, "%s", error.c_str()); close(); return false; }
    ESP_LOGD(TAG, "Sent FRP custom TLS first byte 0x17");
  }
  mbedtls_ssl_free(&ssl_); mbedtls_ssl_init(&ssl_);
  mbedtls_ssl_config_free(&ssl_config_); mbedtls_ssl_config_init(&ssl_config_);
  const char *personal = "esphome-frpc";
  int rc = mbedtls_ctr_drbg_seed(&ctr_drbg_, mbedtls_entropy_func, &entropy_,
                                 reinterpret_cast<const unsigned char *>(personal), strlen(personal));
  if (rc != 0) { error = tls_error_("TLS 随机数初始化失败", rc); ESP_LOGE(TAG, "%s", error.c_str()); close(); return false; }
  rc = mbedtls_ssl_config_defaults(&ssl_config_, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                   MBEDTLS_SSL_PRESET_DEFAULT);
  if (rc != 0) { error = tls_error_("TLS 配置失败", rc); ESP_LOGE(TAG, "%s", error.c_str()); close(); return false; }
  const int *suite = mbedtls_ssl_list_ciphersuites();
  for (int i = 0; suite != nullptr && suite[i] != 0 && i < 16; i++)
    ESP_LOGD(TAG, "TLS cipher[%d]: %s (0x%04X)", i, mbedtls_ssl_get_ciphersuite_name(suite[i]),
             static_cast<unsigned>(suite[i]));
  mbedtls_ssl_conf_sig_algs(&ssl_config_, FRP_TLS_SIGNATURE_ALGORITHMS);
  ESP_LOGD(TAG, "TLS signature algorithms: RSA-PSS-RSAE SHA256/384/512 enabled");
  mbedtls_ssl_conf_rng(&ssl_config_, mbedtls_ctr_drbg_random, &ctr_drbg_);
  const bool use_custom_ca = (ca_cert != nullptr && ca_cert[0] != '\0') && !c.tls_skip_verify;
  if (c.tls_skip_verify) {
    mbedtls_ssl_conf_authmode(&ssl_config_, MBEDTLS_SSL_VERIFY_NONE);
  } else if (use_custom_ca) {
    // 自定义 CA：回调验链（+可选验名），不发送 SNI。
    ESP_LOGD(TAG, "使用自定义 CA 证书，长度 %u 字节", static_cast<unsigned>(strlen(ca_cert)));
    mbedtls_x509_crt_free(&ca_);
    mbedtls_x509_crt_init(&ca_);
    rc = mbedtls_x509_crt_parse(&ca_, reinterpret_cast<const unsigned char *>(ca_cert), strlen(ca_cert) + 1);
    if (rc != 0) {
      error = tls_error_("解析 CA 证书失败", rc);
      ESP_LOGE(TAG, "%s；CA 证书开头: %.100s", error.c_str(), ca_cert);
      close(); return false;
    }
    mbedtls_ssl_conf_authmode(&ssl_config_, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&ssl_config_, &ca_, nullptr);  // 必须设置，否则报 “No CA Chain”
    verify_ctx_.ca = &ca_;
    mbedtls_ssl_conf_verify(&ssl_config_, &FrpTransport::verify_cb_, &verify_ctx_);
  } else if (c.tls_server_name[0]) {
    // 系统 CA + 显式主机名（会发送 SNI）。
    mbedtls_ssl_conf_authmode(&ssl_config_, MBEDTLS_SSL_VERIFY_REQUIRED);
    esp_crt_bundle_attach(&ssl_config_);
  } else {
    error = "开启证书验证需要填写 CA 证书或 TLS Server Name";
    ESP_LOGE(TAG, "%s", error.c_str()); close(); return false;
  }
  rc = mbedtls_ssl_setup(&ssl_, &ssl_config_);
  if (rc != 0) { error = tls_error_("TLS setup 失败", rc); close(); return false; }
  // 与 lucky frpc 一致：服务器地址即使配置域名，也只用于 DNS 解析，
  // TLS 不发送域名 SNI（lucky 服务端会拒绝带域名 SNI 的连接）。
  // 自定义 CA 模式用解析到的服务器 IP 作为 SNI/主机名（满足 mbedTLS 3.x
  // 对 VERIFY_REQUIRED 必须有 hostname 的检查，且服务器接受 IP SNI），
  // 证书校验由自定义回调完成（只验链）。
  if (use_custom_ca) {
    if (peer_ip_[0] && (rc = mbedtls_ssl_set_hostname(&ssl_, peer_ip_)) != 0) {
      error = tls_error_("设置 TLS 主机名失败", rc); close(); return false;
    }
  } else if (!c.tls_skip_verify && c.tls_server_name[0]) {
    if ((rc = mbedtls_ssl_set_hostname(&ssl_, c.tls_server_name)) != 0) {
      error = tls_error_("设置 TLS 主机名失败", rc); close(); return false;
    }
  } else {
    ESP_LOGD(TAG, "TLS SNI 未启用（未配置 tls_server_name）");
  }
  mbedtls_ssl_set_bio(&ssl_, this, send_cb_, recv_cb_, nullptr);
  // 握手期间使用非阻塞 + select，避免对端不响应时无限阻塞。
  int sock_flags = fcntl(fd_, F_GETFL, 0);
  fcntl(fd_, F_SETFL, sock_flags | O_NONBLOCK);
  int handshake_idle = 0;
  int handshake_round = 0;
  while ((rc = mbedtls_ssl_handshake(&ssl_)) != 0) {
    if (rc != MBEDTLS_ERR_SSL_WANT_READ && rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
      error = tls_error_("TLS 握手失败", rc);
      if (rc == MBEDTLS_ERR_NET_RECV_FAILED || rc == MBEDTLS_ERR_NET_SEND_FAILED) {
        error += "; socket errno=" + std::to_string(last_socket_errno_) + " (" + strerror(last_socket_errno_) + ")";
      } else if (peer_closed_) {
        error += "; 服务端在握手期间关闭连接";
      }
      if (rc == MBEDTLS_ERR_NET_RECV_FAILED && last_socket_errno_ == ECONNRESET &&
          first_tls_tx_logged_ && !first_tls_rx_logged_) {
        error += "; ClientHello 已发送，对端未返回任何 TLS 记录即复位；"
                 "请检查 FRPS 同时段日志、来源 IP 限制或入口转发";
      } else {
        error += c.disable_custom_tls_first_byte
                     ? "; 当前未发送 0x17"
                     : "; 当前已发送 0x17";
      }
      ESP_LOGE(TAG, "%s [mbedTLS=%d/-0x%04X]", error.c_str(), rc, static_cast<unsigned>(-rc));
      close(); return false;
    }
    ESP_LOGD(TAG, "TLS 握手第 %d 轮 rc=%d (%s)", ++handshake_round, rc,
             rc == MBEDTLS_ERR_SSL_WANT_READ ? "等待数据" : "等待发送");
    fd_set fds; FD_ZERO(&fds); FD_SET(fd_, &fds);
    timeval tv{1, 0};
    int sr = select(fd_ + 1, (rc == MBEDTLS_ERR_SSL_WANT_READ) ? &fds : nullptr,
                    (rc == MBEDTLS_ERR_SSL_WANT_WRITE) ? &fds : nullptr, nullptr, &tv);
    if (sr < 0) { error = "TLS 握手 select 失败"; ESP_LOGE(TAG, "%s", error.c_str()); close(); return false; }
    if (sr > 0) handshake_idle = 0;
    else if (++handshake_idle > 15) {
      error = "TLS 握手超时（15 秒无数据）";
      ESP_LOGE(TAG, "%s", error.c_str()); close(); return false;
    }
  }
  fcntl(fd_, F_SETFL, sock_flags);
  tls_ = true;
  ESP_LOGI(TAG, "TLS handshake succeeded: %s", mbedtls_ssl_get_version(&ssl_));
  return true;
}

bool FrpTransport::read_all(uint8_t *data, size_t length, std::string &error) {
  size_t off = 0;
  while (off < length) {
    int n = tls_ ? mbedtls_ssl_read(&ssl_, data + off, length - off) : ::recv(fd_, data + off, length - off, 0);
    if (n > 0) { off += n; continue; }
    if (tls_ && (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE)) continue;
    if (n == 0) error = "连接已关闭";
    else {
      int e = errno;
      error = "读取连接失败; socket errno=" + std::to_string(e) + " (" + strerror(e) + ")";
      ESP_LOGE(TAG, "%s", error.c_str());
    }
    return false;
  }
  return true;
}

int FrpTransport::read_some(uint8_t *data, size_t length, std::string &error) {
  while (true) {
    int n = tls_ ? mbedtls_ssl_read(&ssl_, data, length) : ::recv(fd_, data, length, 0);
    if (n > 0) return n;
    if (tls_ && (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE)) continue;
    if (n == 0) error = "连接已关闭";
    else {
      int e = errno;
      error = "读取连接失败; socket errno=" + std::to_string(e) + " (" + strerror(e) + ")";
      ESP_LOGE(TAG, "%s", error.c_str());
    }
    return -1;
  }
}

bool FrpTransport::write_all(const uint8_t *data, size_t length, std::string &error) {
  size_t off = 0;
  while (off < length) {
    int n = tls_ ? mbedtls_ssl_write(&ssl_, data + off, length - off) : ::send(fd_, data + off, length - off, 0);
    if (n > 0) { off += n; continue; }
    if (tls_ && (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE)) continue;
    int e = errno;
    error = "写入连接失败; socket errno=" + std::to_string(e) + " (" + strerror(e) + ")";
    ESP_LOGE(TAG, "%s", error.c_str());
    return false;
  }
  return true;
}

void FrpTransport::close() {
  if (tls_ && fd_ >= 0) mbedtls_ssl_close_notify(&ssl_);
  tls_ = false;
  if (fd_ >= 0) { shutdown(fd_, SHUT_RDWR); ::close(fd_); fd_ = -1; }
}
}  // namespace esphome::frpc
