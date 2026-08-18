#pragma once

#include <atomic>
#include <string>
#include <vector>

#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/core/component.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "frpc_config.h"

struct mg_connection;
struct mg_http_message;

namespace esphome::frpc {

class FrpcComponent : public Component {
 public:
  void setup() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }
  void on_shutdown() override;

  void set_web_port(uint16_t value) { web_port_ = value; }
  void set_web_username(const std::string &value) { web_username_ = value; }
  void set_web_password(const std::string &value) { web_password_ = value; }
  void set_web_task_stack(uint32_t value) { web_task_stack_ = value; }
  void set_frpc_task_stack(uint32_t value) { frpc_task_stack_ = value; }
  void set_use_psram(bool value) { use_psram_ = value; }
  void set_connection_status(binary_sensor::BinarySensor *s) { connection_status_ = s; }
  void set_connection_duration(text_sensor::TextSensor *s) { connection_duration_ = s; }
  void loop() override;

 private:
  enum class State { DISABLED, DISCONNECTED, CONNECTING, CONNECTED, APPLYING, ROLLED_BACK, ERROR };
  static void web_task_entry_(void *arg);
  static void frpc_task_entry_(void *arg);
  static void mongoose_event_(mg_connection *connection, int event, void *event_data);
  void web_task_();
  void frpc_task_();
  void handle_http_(mg_connection *connection, mg_http_message *message);
  bool authorized_(mg_http_message *message) const;
  bool parse_candidate_(mg_http_message *message, FrpcConfig &candidate, std::string &error);
  bool submit_candidate_(const FrpcConfig &candidate, std::string &error);
  std::string config_json_();
  std::string status_json_();
  void set_status_(State state, const std::string &message);
  void load_run_id_();
  void save_run_id_();
  void load_ca_cert_();
  void save_ca_cert_();
  static const char *state_name_(State state);

  uint16_t web_port_{8080};
  std::string web_username_{"admin"};
  std::string web_password_;
  uint32_t web_task_stack_{8192};
  uint32_t frpc_task_stack_{12288};
  bool use_psram_{false};
  ConfigStore store_;
  SemaphoreHandle_t mutex_{nullptr};
  TaskHandle_t frpc_task_handle_{nullptr};
  FrpcConfig active_config_{};
  uint32_t active_generation_{0};
  FrpcConfig pending_config_{};
  uint32_t pending_generation_{0};
  uint8_t pending_slot_{0};
  bool has_pending_{false};
  State state_{State::DISCONNECTED};
  std::string status_message_;
  std::string run_id_;
  std::string ca_cert_;
  std::string pending_ca_cert_;
  std::string saved_run_id_;
  std::string saved_ca_cert_;
  std::atomic<uint32_t> connected_since_{0};
  binary_sensor::BinarySensor *connection_status_{nullptr};
  text_sensor::TextSensor *connection_duration_{nullptr};
  std::string last_duration_str_;
  std::atomic<bool> stop_session_{false};
  std::atomic<bool> shutting_down_{false};
};

}  // namespace esphome::frpc
