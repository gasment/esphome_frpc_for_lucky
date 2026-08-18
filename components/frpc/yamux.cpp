#include "yamux.h"

#include <algorithm>
#include <cstring>

#include "esphome/core/log.h"

namespace esphome::frpc {
static const char *const TAG = "frpc.yamux";
// RISC-V chips (C series/H series/P4) have compact frames; Xtensa chips
// (ESP32/S2/S3) need more stack for the same lwIP/mbedTLS calls.
#if defined(CONFIG_IDF_TARGET_ARCH_RISCV)
static constexpr uint32_t YAMUX_READER_STACK = 6144;
static constexpr uint32_t YAMUX_PING_STACK = 2560;
#else
static constexpr uint32_t YAMUX_READER_STACK = 8192;
static constexpr uint32_t YAMUX_PING_STACK = 4096;
#endif

static uint16_t read_u16_(const uint8_t *p) { return (static_cast<uint16_t>(p[0]) << 8) | p[1]; }
static uint32_t read_u32_(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | p[3];
}
static void write_u16_(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static void write_u32_(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

YamuxStream::YamuxStream(YamuxSession *session, uint32_t id, FrpcPsRamResource *psram_resource)
    : session_(session), id_(id), receive_buffer_(psram_resource) {
  mutex_ = xSemaphoreCreateMutex();
  data_ready_ = xSemaphoreCreateBinary();
  send_ready_ = xSemaphoreCreateBinary();
}

YamuxStream::~YamuxStream() {
  close();
  if (mutex_) vSemaphoreDelete(mutex_);
  if (data_ready_) vSemaphoreDelete(data_ready_);
  if (send_ready_) vSemaphoreDelete(send_ready_);
}

void YamuxStream::receive_(const uint8_t *payload, size_t length, uint16_t flags) {
  xSemaphoreTake(mutex_, portMAX_DELAY);
  if (length > 0) {
    if (receive_offset_ > 0) {
      receive_buffer_.erase(receive_buffer_.begin(), receive_buffer_.begin() + receive_offset_);
      receive_offset_ = 0;
    }
    receive_buffer_.insert(receive_buffer_.end(), payload, payload + length);
  }
  if (flags & (YamuxSession::FLAG_FIN | YamuxSession::FLAG_RST)) remote_closed_ = true;
  xSemaphoreGive(mutex_);
  xSemaphoreGive(data_ready_);
}

void YamuxStream::add_send_window_(uint32_t delta, uint16_t flags) {
  xSemaphoreTake(mutex_, portMAX_DELAY);
  if (UINT32_MAX - send_window_ < delta) send_window_ = UINT32_MAX;
  else send_window_ += delta;
  if (flags & (YamuxSession::FLAG_FIN | YamuxSession::FLAG_RST)) remote_closed_ = true;
  xSemaphoreGive(mutex_);
  xSemaphoreGive(send_ready_);
  if (flags & (YamuxSession::FLAG_FIN | YamuxSession::FLAG_RST)) xSemaphoreGive(data_ready_);
}

void YamuxStream::fail_(const std::string &error) {
  xSemaphoreTake(mutex_, portMAX_DELAY);
  error_ = error;
  remote_closed_ = true;
  xSemaphoreGive(mutex_);
  xSemaphoreGive(data_ready_);
  xSemaphoreGive(send_ready_);
}

bool YamuxStream::wait_readable(uint32_t timeout_ms) {
  xSemaphoreTake(mutex_, portMAX_DELAY);
  bool ready = receive_offset_ < receive_buffer_.size() || remote_closed_ || !error_.empty();
  xSemaphoreGive(mutex_);
  if (ready) return true;
  return xSemaphoreTake(data_ready_, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

int YamuxStream::read_some(uint8_t *data, size_t length, uint32_t timeout_ms, std::string &error) {
  if (length == 0) return 0;
  while (true) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    size_t available = receive_buffer_.size() - receive_offset_;
    if (available > 0) {
      size_t count = std::min(length, available);
      memcpy(data, receive_buffer_.data() + receive_offset_, count);
      receive_offset_ += count;
      if (receive_offset_ == receive_buffer_.size()) { receive_buffer_.clear(); receive_offset_ = 0; }
      xSemaphoreGive(mutex_);
      // 批量补充接收窗口：每读 1KB 就发一个 WindowUpdate 会让吞吐被公网 RTT
      // 锁死（约 10-20KB/s）。累积到 INITIAL_WINDOW/16 再发，显著降低往返次数。
      pending_window_update_ += static_cast<uint32_t>(count);
      if (pending_window_update_ >= (YamuxSession::INITIAL_WINDOW / 4)) {
        std::string ignored;
        session_->send_frame_(YamuxSession::TYPE_WINDOW_UPDATE, 0, id_, pending_window_update_, nullptr, ignored);
        pending_window_update_ = 0;
      }
      return static_cast<int>(count);
    }
    bool closed = remote_closed_;
    std::string stream_error = error_;
    xSemaphoreGive(mutex_);
    if (!stream_error.empty()) { error = stream_error; return -1; }
    if (closed) { error = "Yamux stream 已关闭"; return -1; }
    if (!session_->running()) { error = "Yamux session 已关闭"; return -1; }
    if (xSemaphoreTake(data_ready_, timeout_ms == UINT32_MAX ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms)) != pdTRUE) return 0;
  }
}

bool YamuxStream::read_all(uint8_t *data, size_t length, std::string &error) {
  size_t offset = 0;
  while (offset < length) {
    int n = read_some(data + offset, length - offset, UINT32_MAX, error);
    if (n <= 0) return false;
    offset += n;
  }
  return true;
}

bool YamuxStream::write_all(const uint8_t *data, size_t length, std::string &error) {
  size_t offset = 0;
  while (offset < length) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    uint32_t window = send_window_;
    bool closed = remote_closed_ || local_closed_;
    std::string stream_error = error_;
    xSemaphoreGive(mutex_);
    if (!stream_error.empty()) { error = stream_error; return false; }
    if (closed || !session_->running()) { error = "Yamux stream 不可写"; return false; }
    if (window == 0) { xSemaphoreTake(send_ready_, portMAX_DELAY); continue; }
    uint32_t count = std::min<uint32_t>(std::min<size_t>(length - offset, YamuxSession::MAX_FRAME), window);
    if (!session_->send_frame_(YamuxSession::TYPE_DATA, 0, id_, count, data + offset, error)) return false;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    send_window_ -= std::min(send_window_, count);
    xSemaphoreGive(mutex_);
    offset += count;
  }
  return true;
}

void YamuxStream::close() {
  if (mutex_ == nullptr) return;
  xSemaphoreTake(mutex_, portMAX_DELAY);
  bool send_close = !local_closed_;
  local_closed_ = true;
  xSemaphoreGive(mutex_);
  if (send_close && session_ != nullptr && session_->running()) {
    std::string ignored;
    session_->send_frame_(YamuxSession::TYPE_WINDOW_UPDATE, YamuxSession::FLAG_FIN, id_, 0, nullptr, ignored);
    session_->remove_stream_(id_);
  }
}

YamuxSession::YamuxSession() {
  streams_mutex_ = xSemaphoreCreateMutex();
  write_mutex_ = xSemaphoreCreateMutex();
  reader_stopped_ = xSemaphoreCreateBinary();
  keepalive_stopped_ = xSemaphoreCreateBinary();
}

YamuxSession::~YamuxSession() {
  close();
  if (streams_mutex_) vSemaphoreDelete(streams_mutex_);
  if (write_mutex_) vSemaphoreDelete(write_mutex_);
  if (reader_stopped_) vSemaphoreDelete(reader_stopped_);
  if (keepalive_stopped_) vSemaphoreDelete(keepalive_stopped_);
}

bool YamuxSession::connect(const FrpcConfig &config, const char *ca_cert, bool use_psram, std::string &error) {
  use_psram_ = use_psram;
  psram_resource_.set_use_psram(use_psram);
  if (!streams_mutex_ || !write_mutex_ || !reader_stopped_ || !keepalive_stopped_) {
    error = "创建 Yamux 同步对象失败";
    return false;
  }
  transport_ = std::make_unique<FrpTransport>();
  if (!transport_->connect(config, ca_cert, error)) { transport_.reset(); return false; }
  running_ = true;
  keepalive_interval_s_ = std::max<uint32_t>(1, config.tcp_mux_keepalive_s);
  if (xTaskCreate(reader_entry_, "frpc_yamux", YAMUX_READER_STACK, this, 5, &reader_task_) != pdPASS) {
    running_ = false; transport_->close(); transport_.reset(); error = "创建 Yamux 接收任务失败"; return false;
  }
  if (xTaskCreate(keepalive_entry_, "frpc_ymx_ping", YAMUX_PING_STACK, this, 3, &keepalive_task_) != pdPASS) {
    running_ = false; transport_->close(); error = "创建 Yamux 心跳任务失败"; return false;
  }
  ESP_LOGI(TAG, "Yamux client session started");
  return true;
}

std::shared_ptr<YamuxStream> YamuxSession::open_stream(std::string &error) {
  if (!running_) { error = "Yamux session 未连接"; return nullptr; }
  xSemaphoreTake(streams_mutex_, portMAX_DELAY);
  uint32_t id = next_stream_id_;
  if (id >= UINT32_MAX - 1) { xSemaphoreGive(streams_mutex_); error = "Yamux stream ID 已耗尽"; return nullptr; }
  next_stream_id_ += 2;
  auto stream = std::shared_ptr<YamuxStream>(new YamuxStream(this, id, &psram_resource_));
  if (!stream->valid_()) { xSemaphoreGive(streams_mutex_); error = "创建 Yamux stream 同步对象失败"; return nullptr; }
  streams_[id] = stream;
  xSemaphoreGive(streams_mutex_);
  // A zero-delta WindowUpdate with SYN opens the stream while retaining the
  // protocol's 256 KiB receive credit, which is safer for constrained ESP32 RAM.
  if (!send_frame_(TYPE_WINDOW_UPDATE, FLAG_SYN, id, 0, nullptr, error)) {
    remove_stream_(id); return nullptr;
  }
  ESP_LOGV(TAG, "Opened Yamux stream %u", static_cast<unsigned>(id));
  return stream;
}

bool YamuxSession::send_frame_(uint8_t type, uint16_t flags, uint32_t stream_id, uint32_t length,
                               const uint8_t *payload, std::string &error) {
  if (!running_ || !transport_) { error = "Yamux session 已关闭"; return false; }
  uint8_t header[12]{};
  header[0] = 0; header[1] = type; write_u16_(header + 2, flags); write_u32_(header + 4, stream_id); write_u32_(header + 8, length);
  xSemaphoreTake(write_mutex_, portMAX_DELAY);
  bool ok = transport_->write_all(header, sizeof(header), error);
  if (ok && type == TYPE_DATA && length > 0) ok = transport_->write_all(payload, length, error);
  xSemaphoreGive(write_mutex_);
  if (!ok) { running_ = false; fail_all_(error); }
  return ok;
}

std::shared_ptr<YamuxStream> YamuxSession::find_stream_(uint32_t id) {
  xSemaphoreTake(streams_mutex_, portMAX_DELAY);
  auto it = streams_.find(id);
  auto stream = it == streams_.end() ? nullptr : it->second;
  xSemaphoreGive(streams_mutex_);
  return stream;
}

void YamuxSession::remove_stream_(uint32_t id) {
  xSemaphoreTake(streams_mutex_, portMAX_DELAY);
  streams_.erase(id);
  xSemaphoreGive(streams_mutex_);
}

void YamuxSession::fail_all_(const std::string &error) {
  xSemaphoreTake(streams_mutex_, portMAX_DELAY);
  auto streams = streams_;
  xSemaphoreGive(streams_mutex_);
  for (auto &entry : streams) entry.second->fail_(error);
}

void YamuxSession::reader_entry_(void *arg) { static_cast<YamuxSession *>(arg)->reader_(); vTaskDelete(nullptr); }

void YamuxSession::reader_() {
  std::string error;
  while (running_) {
    uint8_t header[12];
    if (!transport_->read_all(header, sizeof(header), error)) break;
    uint8_t version = header[0], type = header[1];
    uint16_t flags = read_u16_(header + 2);
    uint32_t stream_id = read_u32_(header + 4), length = read_u32_(header + 8);
    if (version != 0 || type > TYPE_GO_AWAY) { error = "收到无效 Yamux 帧头"; break; }
    if (type == TYPE_DATA) {
      if (length > INITIAL_WINDOW) { error = "Yamux DATA 帧超过 ESP32 接收窗口限制"; break; }
      uint8_t *payload = length > 0 ? frpc_alloc(length, use_psram_) : nullptr;
      if (length > 0 && payload == nullptr) { error = "Yamux DATA OOM"; break; }
      if (length > 0 && !transport_->read_all(payload, length, error)) {
        frpc_free(payload);
        break;
      }
      auto stream = find_stream_(stream_id);
      if (stream) stream->receive_(payload, length, flags);
      else { std::string ignored; send_frame_(TYPE_WINDOW_UPDATE, FLAG_RST, stream_id, 0, nullptr, ignored); }
      if (payload != nullptr) frpc_free(payload);
    } else if (type == TYPE_WINDOW_UPDATE) {
      auto stream = find_stream_(stream_id);
      if (stream) stream->add_send_window_(length, flags);
      else if (flags & FLAG_SYN) { std::string ignored; send_frame_(TYPE_WINDOW_UPDATE, FLAG_RST, stream_id, 0, nullptr, ignored); }
    } else if (type == TYPE_PING) {
      if (flags & FLAG_SYN) {
        std::string ignored; send_frame_(TYPE_PING, FLAG_ACK, 0, length, nullptr, ignored);
        ESP_LOGD(TAG, "peer ping %u -> ack", static_cast<unsigned>(length));
      } else if (flags & FLAG_ACK) {
        last_ping_ack_ = length;
      }
    } else {
      error = "FRPS 发送 Yamux GO_AWAY，错误码=" + std::to_string(length);
      break;
    }
  }
  if (error.empty()) error = "Yamux session 已结束";
  ESP_LOGW(TAG, "%s", error.c_str());
  running_ = false;
  fail_all_(error);
  if (transport_) transport_->close();
  xSemaphoreGive(reader_stopped_);
  reader_task_ = nullptr;
}

void YamuxSession::keepalive_entry_(void *arg) { static_cast<YamuxSession *>(arg)->keepalive_(); vTaskDelete(nullptr); }

void YamuxSession::keepalive_() {
  while (running_) {
    for (uint32_t elapsed = 0; elapsed < keepalive_interval_s_ * 10U && running_; elapsed++)
      vTaskDelay(pdMS_TO_TICKS(100));
    if (!running_) break;
    uint32_t id = ping_id_.fetch_add(1);
    last_ping_ack_ = UINT32_MAX;
    std::string error;
    if (!send_frame_(TYPE_PING, FLAG_SYN, 0, id, nullptr, error)) break;
    for (uint32_t elapsed = 0; elapsed < 100U && running_ && last_ping_ack_.load() != id; elapsed++)
      vTaskDelay(pdMS_TO_TICKS(100));
    if (running_ && last_ping_ack_.load() != id) {
      ESP_LOGW(TAG, "Yamux ping %u timed out", static_cast<unsigned>(id));
      running_ = false;
      if (transport_) transport_->close();
      fail_all_("Yamux keepalive 超时");
      break;
    }
    ESP_LOGD(TAG, "yamux keepalive ping %u OK", static_cast<unsigned>(id));
  }
  xSemaphoreGive(keepalive_stopped_);
  keepalive_task_ = nullptr;
}

void YamuxSession::close() {
  bool was_running = running_.exchange(false);
  if (transport_) transport_->close();
  if (reader_task_ != nullptr && xTaskGetCurrentTaskHandle() != reader_task_)
    xSemaphoreTake(reader_stopped_, pdMS_TO_TICKS(2000));
  if (keepalive_task_ != nullptr && xTaskGetCurrentTaskHandle() != keepalive_task_)
    xSemaphoreTake(keepalive_stopped_, pdMS_TO_TICKS(2000));
  if (was_running) fail_all_("Yamux session 已关闭");
}
}  // namespace esphome::frpc
