#include "its_g5_receiver.h"

#include <cinttypes>
#include <cstring>

#include "esp_err.h"
#include "esp_wifi.h"

#include "esphome/core/log.h"

namespace esphome::its_g5_receiver {

ESPHOME_LOG_TAG(TAG, "its_g5_receiver");

// Size of the ring buffer between the RX callback and loop(). Holds about 100
// typical CAMs; frames that arrive while it is full are dropped and counted.
static constexpr size_t RX_BUFFER_SIZE = 32 * 1024;

// Largest frame accepted: the classic 802.11 maximum frame size, which is
// more than any C-ITS frame needs. Longer frames are dropped and counted.
static constexpr size_t MAX_FRAME_LEN = 2346;

// Maximum number of frames processed per loop() iteration, to bound the time
// spent in a single loop when frames arrive in bursts.
static constexpr uint32_t MAX_FRAMES_PER_LOOP = 16;

// Interval for publishing the counters that changed.
static constexpr uint32_t COUNTER_PUBLISH_INTERVAL_ID = 0;
static constexpr uint32_t COUNTER_PUBLISH_INTERVAL_MS = 1000;

// Interval for trying to start the sniffer, cancelled once it runs.
static constexpr uint32_t SNIFFER_START_INTERVAL_ID = 1;
static constexpr uint32_t SNIFFER_START_INTERVAL_MS = 1000;

// Undocumented PHY helpers provided by the Espressif PHY blob (libphy.a).
// These are what actually enable 802.11p / ITS-G5 reception on the ESP32-C5.
extern "C" void phy_11p_set(int enable, int unknown);
extern "C" void phy_change_channel(int channel, int a, int b, int c);

ITSG5Receiver *ITSG5Receiver::instance_ = nullptr;

float ITSG5Receiver::get_setup_priority() const {
  // Set up after WiFi/network so the PHY is ready.
  return setup_priority::AFTER_WIFI;
}

void ITSG5Receiver::setup() {
  ITSG5Receiver::instance_ = this;

  // Initialize WiFi in NULL mode: we never associate, we only use the PHY in
  // promiscuous mode (mirrors the reference firmware's initialize_wifi()).
  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  esp_err_t err = esp_wifi_init(&cfg);
  if (err == ESP_OK)
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
  if (err == ESP_OK)
    err = esp_wifi_set_mode(WIFI_MODE_NULL);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "WiFi init error: %s", esp_err_to_name(err));
    this->mark_failed(LOG_STR("WiFi init failed"));
    return;
  }

  this->rx_buffer_ = xRingbufferCreate(RX_BUFFER_SIZE, RINGBUF_TYPE_NOSPLIT);
  if (this->rx_buffer_ == nullptr) {
    this->mark_failed(LOG_STR("Failed to create RX buffer"));
    return;
  }
  this->frame_.reserve(MAX_FRAME_LEN);

  if (this->enabled_) {
    this->enabled_ = false;
    this->enable();
  }
#ifdef USE_SENSOR
  if (this->bytes_received_sensor_ != nullptr || this->packets_received_sensor_ != nullptr ||
      this->packets_dropped_sensor_ != nullptr) {
    this->set_interval(COUNTER_PUBLISH_INTERVAL_ID, COUNTER_PUBLISH_INTERVAL_MS,
                       [this]() { this->publish_counters_(); });
  }
#endif
}

void ITSG5Receiver::loop() {
  // Drain the frames buffered by the promiscuous RX callback and call the
  // on_packet callbacks for each. Doing this in loop() keeps the RX callback
  // lightweight and runs the user's automation in the main loop context.
  for (uint32_t i = 0; i < MAX_FRAMES_PER_LOOP; i++) {
    size_t item_size;
    auto *item = static_cast<uint8_t *>(xRingbufferReceive(this->rx_buffer_, &item_size, 0));
    if (item == nullptr) {
      break;
    }

    FrameHeader header;
    memcpy(&header, item, sizeof(header));
    const uint8_t *payload = item + sizeof(header);
    this->frame_.assign(payload, payload + header.length);
    // Return the item before the callbacks run, so the RX callback can reuse
    // the space while the automation is busy.
    vRingbufferReturnItem(this->rx_buffer_, item);

    this->bytes_received_count_ += header.length;
    this->packets_received_count_++;
    this->packet_callbacks_.call(this->frame_, header.rssi, header.channel, header.rate);
  }
}

#ifdef USE_SENSOR
void ITSG5Receiver::publish_counters_() {
  const uint32_t dropped = this->packets_dropped_count_.load(std::memory_order_relaxed);

  const bool bytes_changed =
      this->bytes_received_sensor_ != nullptr && this->bytes_received_count_ != this->last_published_bytes_;
  const bool received_changed =
      this->packets_received_sensor_ != nullptr && this->packets_received_count_ != this->last_published_received_;
  const bool dropped_changed = this->packets_dropped_sensor_ != nullptr && dropped != this->last_published_dropped_;

  if (bytes_changed) {
    this->last_published_bytes_ = this->bytes_received_count_;
    // A sensor state is a float, so the value stays exact only up to 2^24
    // bytes (16 MiB). Beyond that it rounds to the float grid; the counter
    // itself keeps counting exactly.
    this->bytes_received_sensor_->publish_state(static_cast<float>(this->bytes_received_count_));
  }
  if (received_changed) {
    this->last_published_received_ = this->packets_received_count_;
    this->packets_received_sensor_->publish_state(this->packets_received_count_);
  }
  if (dropped_changed) {
    this->last_published_dropped_ = dropped;
    this->packets_dropped_sensor_->publish_state(dropped);
  }
}
#endif

void ITSG5Receiver::enable() {
  if (this->enabled_) {
    return;
  }
  this->enabled_ = true;
  // Before setup() only the wish is stored, setup() then starts the sniffer.
  if (this->rx_buffer_ == nullptr) {
    return;
  }
  this->set_interval(SNIFFER_START_INTERVAL_ID, SNIFFER_START_INTERVAL_MS, [this]() { this->start_sniffer_(); });
  this->start_sniffer_();
}

void ITSG5Receiver::disable() {
  if (!this->enabled_) {
    return;
  }
  this->enabled_ = false;
  if (this->rx_buffer_ == nullptr) {
    return;
  }
  this->cancel_interval(SNIFFER_START_INTERVAL_ID);
  this->status_clear_warning();
  // Also after a failed start, which can leave promiscuous mode on.
  const esp_err_t err = esp_wifi_set_promiscuous(false);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Stopping sniffer failed: %s", esp_err_to_name(err));
  }
  this->receiving_ = false;
  ESP_LOGI(TAG, "Sniffer stopped");
}

void ITSG5Receiver::start_sniffer_() {
  const esp_err_t err = this->enable_sniffer_();
  if (err != ESP_OK) {
    // Retried on the next interval, so log only the first failure in a row.
    if (!this->status_has_warning()) {
      ESP_LOGW(TAG, "Starting sniffer failed: %s", esp_err_to_name(err));
    }
    this->status_set_warning();
    return;
  }

  this->status_clear_warning();
  this->receiving_ = true;
  this->cancel_interval(SNIFFER_START_INTERVAL_ID);
  ESP_LOGI(TAG, "Sniffer started on %" PRIu32 " MHz", this->channel_);
}

esp_err_t ITSG5Receiver::enable_sniffer_() {
  // Capture all frame types except those failing the frame check sequence.
  wifi_promiscuous_filter_t filter = {};
  filter.filter_mask = WIFI_PROMIS_FILTER_MASK_ALL & ~WIFI_PROMIS_FILTER_MASK_FCSFAIL;
  esp_err_t err = esp_wifi_set_promiscuous_filter(&filter);
  if (err == ESP_OK)
    err = esp_wifi_set_promiscuous_rx_cb(ITSG5Receiver::promiscuous_rx_cb_);
  if (err == ESP_OK)
    err = esp_wifi_set_promiscuous(true);
  if (err != ESP_OK) {
    return err;
  }

  // Enable 802.11p mode (enable, unknown - must be 0).
  phy_11p_set(1, 0);

  // Select a channel with a frequency close to the desired one first, as the
  // reference firmware does.
  err = esp_wifi_set_channel(140, WIFI_SECOND_CHAN_NONE);
  if (err != ESP_OK) {
    return err;
  }

  // Switch to the exact ITS-G5 channel (channel, ignored, ignored, ht_mode?).
  phy_change_channel(static_cast<int>(this->channel_), 1, 0, 0);
  return ESP_OK;
}

void ITSG5Receiver::promiscuous_rx_cb_(void *recv_buf, wifi_promiscuous_pkt_type_t type) {
  ITSG5Receiver *self = ITSG5Receiver::instance_;
  if (self != nullptr) {
    self->handle_rx_(recv_buf, type);
  }
}

void ITSG5Receiver::handle_rx_(void *recv_buf, wifi_promiscuous_pkt_type_t type) {
  auto *packet = static_cast<wifi_promiscuous_pkt_t *>(recv_buf);

  // The reference firmware ignores MISC frames and frames with rx_state set.
  if (type == WIFI_PKT_MISC || packet->rx_ctrl.rx_state != 0) {
    return;
  }

  // On the ESP32-C5 (HE-capable), the usable length is dump_len (excludes FCS).
  uint32_t length = packet->rx_ctrl.dump_len;

  // Optionally only forward broadcast frames (destination address at offset 4
  // in an 802.11 QoS data frame is FF:FF:FF:FF:FF:FF).
  if (this->broadcast_only_) {
    static const uint8_t broadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    if (length < (4 + 6) || memcmp(&packet->payload[4], broadcast, 6) != 0) {
      return;
    }
  }

  // Copy the frame into the ring buffer and hand it to loop(); the receive
  // buffer is only valid for the duration of this callback. Never block here:
  // a frame that does not fit is dropped and counted, but not logged (hot path).
  void *item = nullptr;
  if (length > MAX_FRAME_LEN ||
      xRingbufferSendAcquire(this->rx_buffer_, &item, sizeof(FrameHeader) + length, 0) != pdTRUE) {
    this->packets_dropped_count_.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  FrameHeader header{};
  header.length = static_cast<uint16_t>(length);
  header.rssi = packet->rx_ctrl.rssi;
  header.channel = packet->rx_ctrl.channel;
  header.rate = packet->rx_ctrl.rate;
  auto *dest = static_cast<uint8_t *>(item);
  memcpy(dest, &header, sizeof(header));
  memcpy(dest + sizeof(header), packet->payload, length);
  xRingbufferSendComplete(this->rx_buffer_, item);
}

void ITSG5Receiver::dump_config() {
  ESP_LOGCONFIG(TAG,
                "ITS-G5 Receiver:\n"
                "  Channel: %" PRIu32 " MHz\n"
                "  Broadcast only: %s\n"
                "  Enabled: %s",
                this->channel_, YESNO(this->broadcast_only_), YESNO(this->enabled_));
#ifdef USE_SENSOR
  LOG_SENSOR("  ", "Bytes Received", this->bytes_received_sensor_);
  LOG_SENSOR("  ", "Packets Received", this->packets_received_sensor_);
  LOG_SENSOR("  ", "Packets Dropped", this->packets_dropped_sensor_);
#endif
}

}  // namespace esphome::its_g5_receiver
