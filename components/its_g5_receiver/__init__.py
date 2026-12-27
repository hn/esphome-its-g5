"""ITS-G5 (802.11p) receiver component for ESPHome.

Puts the ESP32-C5 WiFi PHY into 802.11p / ITS-G5 mode and captures C-ITS frames
in promiscuous mode. Each captured frame fires an ``on_packet`` trigger with the
raw frame bytes and reception metadata, so the user decides what to do with it
(publish to MQTT, forward over HTTP, log, ...).

The component is transport agnostic: it only depends on ``network`` (any uplink:
ethernet, an LTE modem, ...) and the ``esp32`` platform. It claims the WiFi PHY
exclusively for 802.11p, hence it conflicts with the ``wifi`` component.
"""

from esphome import automation
import esphome.codegen as cg
from esphome.components import esp32
from esphome.components.const import CONF_ON_PACKET
import esphome.config_validation as cv
from esphome.const import CONF_CHANNEL, CONF_ENABLE_ON_BOOT, CONF_ID
from esphome.types import ConfigType

CODEOWNERS = ["@hn"]

# Any uplink (network) is enough; MQTT is not required by the component itself.
# The esp32 platform is required because we call into the ESP-IDF WiFi/PHY APIs.
DEPENDENCIES = ["esp32", "network"]

# We drive the WiFi PHY directly (WIFI_MODE_NULL + promiscuous + 802.11p), so
# the regular wifi component (STA/AP connection stack) must not be present.
CONFLICTS_WITH = ["wifi"]

DOMAIN = "its_g5_receiver"

CONF_BROADCAST_ONLY = "broadcast_only"

# Exported for the sensor platform (sensor.py).
CONF_ITS_G5_RECEIVER_ID = "its_g5_receiver_id"

its_g5_receiver_ns = cg.esphome_ns.namespace("its_g5_receiver")
ITSG5Receiver = its_g5_receiver_ns.class_("ITSG5Receiver", cg.Component)

CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(ITSG5Receiver),
            # ITS-G5 channel frequency in MHz. Reference firmware:
            # G5CC = 5900, G5SC2 = 5890, G5SC1 = 5880, G5SC3 = 5870, G5SC4 = 5860.
            cv.Optional(CONF_CHANNEL, default=5900): cv.one_of(
                5860, 5870, 5880, 5890, 5900, int=True
            ),
            # Only forward broadcast frames (destination FF:FF:FF:FF:FF:FF).
            cv.Optional(CONF_BROADCAST_ONLY, default=True): cv.boolean,
            cv.Optional(CONF_ENABLE_ON_BOOT, default=True): cv.boolean,
            cv.Optional(CONF_ON_PACKET): automation.validate_automation(),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    # The 802.11p PHY functions only exist in the ESP32-C5 PHY library.
    esp32.only_on_variant(supported=[esp32.VARIANT_ESP32C5]),
)


async def to_code(config: ConfigType) -> None:
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    cg.add(var.set_channel(config[CONF_CHANNEL]))
    cg.add(var.set_broadcast_only(config[CONF_BROADCAST_ONLY]))
    cg.add(var.set_enable_on_boot(config[CONF_ENABLE_ON_BOOT]))

    for conf in config.get(CONF_ON_PACKET, []):
        await automation.build_callback_automation(
            var,
            "add_on_packet_callback",
            [
                (cg.std_vector.template(cg.uint8), "x"),
                (cg.float_, "rssi"),
                (cg.int_, "channel"),
                (cg.int_, "rate"),
            ],
            conf,
        )

    # Without the wifi component, esp_wifi is left out of the build, so
    # esp_wifi_init() and the PHY symbols (phy_11p_set, phy_change_channel)
    # would fail to link.
    esp32.request_wifi()


ITS_G5_RECEIVER_AUTOMATION_SCHEMA = automation.maybe_simple_id(
    {
        cv.GenerateID(): cv.use_id(ITSG5Receiver),
    }
)

automation.register_apply_condition(
    "its_g5_receiver.enabled", ITS_G5_RECEIVER_AUTOMATION_SCHEMA, "is_enabled()"
)

for _name, _call in (
    ("its_g5_receiver.enable", "enable()"),
    ("its_g5_receiver.disable", "disable()"),
):
    automation.register_apply_action(
        _name, ITS_G5_RECEIVER_AUTOMATION_SCHEMA, automation.ApplyCall(_call)
    )
