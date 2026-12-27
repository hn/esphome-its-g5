#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"

#include "esp_err.h"
#include "esp_wifi_types.h"

#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif

namespace esphome::its_g5_receiver {

// Header of one captured frame in the RX ring buffer, followed by the frame bytes.
struct FrameHeader {
  uint16_t length;
  int8_t rssi;
  uint8_t channel;
  uint8_t rate;
};

class ITSG5Receiver final : public Component {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override;

  void set_channel(uint32_t channel) { this->channel_ = channel; }
  void set_broadcast_only(bool broadcast_only) { this->broadcast_only_ = broadcast_only; }
  void set_enable_on_boot(bool enable_on_boot) { this->enabled_ = enable_on_boot; }

  void enable();
  void disable();
  bool is_enabled() const { return this->enabled_; }
  // Enabled and the sniffer has started.
  bool is_receiving() const { return this->receiving_; }
#ifdef USE_SENSOR
  SUB_SENSOR(bytes_received)
  SUB_SENSOR(packets_received)
  SUB_SENSOR(packets_dropped)
#endif

  template<typename F> void add_on_packet_callback(F &&callback) {
    this->packet_callbacks_.add(std::forward<F>(callback));
  }

 protected:
  // Start the sniffer. Runs from an interval that is cancelled on success, so
  // a failed start is retried.
  void start_sniffer_();
  // Enable promiscuous mode and switch the PHY into 802.11p on the configured
  // channel.
  esp_err_t enable_sniffer_();

  // Static trampoline registered with esp_wifi_set_promiscuous_rx_cb.
  static void promiscuous_rx_cb_(void *recv_buf, wifi_promiscuous_pkt_type_t type);
  // Instance handler invoked by the trampoline (runs in the WiFi task context).
  void handle_rx_(void *recv_buf, wifi_promiscuous_pkt_type_t type);

#ifdef USE_SENSOR
  // Publish the counters that changed since the last call.
  void publish_counters_();
#endif

  uint32_t channel_{5900};
  bool broadcast_only_{true};
  bool enabled_{true};
  bool receiving_{false};

  // Frames handed from the RX callback to loop(). Allocated once in setup(),
  // so receiving does not allocate.
  RingbufHandle_t rx_buffer_{nullptr};
  // Holds the frame passed to the callbacks. Reserved in setup() for the
  // largest frame, so assigning a frame does not allocate.
  std::vector<uint8_t> frame_;

  LazyCallbackManager<void(const std::vector<uint8_t> &, float, int, int)> packet_callbacks_;

  // Total size of the received frames, summed over the same frames that
  // packets_received_count_ counts. Each frame contributes rx_ctrl.dump_len,
  // i.e. the raw frame without its FCS. Only touched from loop().
  uint64_t bytes_received_count_{0};
  // Initialized to a sentinel so the first publish_counters_() call emits the
  // initial 0 (instead of the sensor staying "unavailable" until a frame).
  uint64_t last_published_bytes_{UINT64_MAX};

  // Received (and accepted) frames. Only touched from loop().
  uint32_t packets_received_count_{0};
  uint32_t last_published_received_{UINT32_MAX};

  // Frames dropped in the RX callback (too large or RX buffer full).
  // Incremented from the WiFi task context, read from loop(), hence atomic.
  std::atomic<uint32_t> packets_dropped_count_{0};
  uint32_t last_published_dropped_{UINT32_MAX};

  // The promiscuous callback is a plain C callback with no user argument, so we
  // reach the (single) instance through this static pointer.
  static ITSG5Receiver *instance_;
};

}  // namespace esphome::its_g5_receiver
