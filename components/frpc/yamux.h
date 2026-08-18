#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "frpc_mem.h"
#include "frp_transport.h"

namespace esphome::frpc {

class YamuxSession;

class YamuxStream {
 public:
  ~YamuxStream();
  bool read_all(uint8_t *data, size_t length, std::string &error);
  int read_some(uint8_t *data, size_t length, uint32_t timeout_ms, std::string &error);
  bool write_all(const uint8_t *data, size_t length, std::string &error);
  bool wait_readable(uint32_t timeout_ms);
  void close();
  uint32_t id() const { return id_; }

 private:
  friend class YamuxSession;
  YamuxStream(YamuxSession *session, uint32_t id, FrpcPsRamResource *psram_resource);
  void receive_(const uint8_t *payload, size_t length, uint16_t flags);
  void add_send_window_(uint32_t delta, uint16_t flags);
  void fail_(const std::string &error);
  bool valid_() const { return mutex_ != nullptr && data_ready_ != nullptr && send_ready_ != nullptr; }

  YamuxSession *session_;
  uint32_t id_;
  SemaphoreHandle_t mutex_{nullptr};
  SemaphoreHandle_t data_ready_{nullptr};
  SemaphoreHandle_t send_ready_{nullptr};
  std::pmr::vector<uint8_t> receive_buffer_;
  size_t receive_offset_{0};
  uint32_t send_window_{256U * 1024U};
  uint32_t pending_window_update_{0};
  bool remote_closed_{false};
  bool local_closed_{false};
  std::string error_;
};

class YamuxSession {
 public:
  YamuxSession();
  ~YamuxSession();
  bool connect(const FrpcConfig &config, const char *ca_cert, bool use_psram, std::string &error);
  std::shared_ptr<YamuxStream> open_stream(std::string &error);
  void close();
  bool running() const { return running_.load(); }
  int fd() const { return transport_ ? transport_->fd() : -1; }

 private:
  friend class YamuxStream;
  enum : uint8_t { TYPE_DATA = 0, TYPE_WINDOW_UPDATE = 1, TYPE_PING = 2, TYPE_GO_AWAY = 3 };
  enum : uint16_t { FLAG_SYN = 1, FLAG_ACK = 2, FLAG_FIN = 4, FLAG_RST = 8 };
  static constexpr uint32_t INITIAL_WINDOW = 256U * 1024U;
  static constexpr uint32_t MAX_FRAME = 64U * 1024U;

  static void reader_entry_(void *arg);
  static void keepalive_entry_(void *arg);
  void reader_();
  void keepalive_();
  bool send_frame_(uint8_t type, uint16_t flags, uint32_t stream_id, uint32_t length,
                   const uint8_t *payload, std::string &error);
  void remove_stream_(uint32_t id);
  void fail_all_(const std::string &error);
  std::shared_ptr<YamuxStream> find_stream_(uint32_t id);

  std::unique_ptr<FrpTransport> transport_;
  FrpcPsRamResource psram_resource_;
  SemaphoreHandle_t streams_mutex_{nullptr};
  SemaphoreHandle_t write_mutex_{nullptr};
  SemaphoreHandle_t reader_stopped_{nullptr};
  SemaphoreHandle_t keepalive_stopped_{nullptr};
  std::map<uint32_t, std::shared_ptr<YamuxStream>> streams_;
  uint32_t next_stream_id_{1};
  std::atomic<bool> running_{false};
  TaskHandle_t reader_task_{nullptr};
  TaskHandle_t keepalive_task_{nullptr};
  uint32_t keepalive_interval_s_{30};
  std::atomic<uint32_t> ping_id_{0};
  std::atomic<uint32_t> last_ping_ack_{UINT32_MAX};
  bool use_psram_{false};
};

}  // namespace esphome::frpc
