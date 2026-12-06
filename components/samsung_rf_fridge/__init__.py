"""Samsung RF-series French-door refrigerators: display bus (CN01) component.

Developed on an SRF5300SD (main board DA92-01364D). The main board polls the door display over an inverted
9600 8N1 UART and the display answers with key codes; see docs/protocol.md.

  bus_rx_pin      <- main board TX: digits and icons the main board sends to the display
  main_tx_pin     -> main board RX: the ESP's replies (inline mode only)
  display_rx_pin  <- display TX: key presses of a physical display (optional; unused without a display)

inline: false  listen only, wired in parallel with the display. main_tx_pin must stay unconnected.
inline: true   the ESP answers every poll itself ("virtual display"). Needed for control from Home Assistant.
"""

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome import pins
from esphome.components import binary_sensor, climate, sensor, switch, text_sensor
from esphome.const import (
    CONF_ID,
    DEVICE_CLASS_CONNECTIVITY,
    DEVICE_CLASS_DOOR,
    DEVICE_CLASS_PROBLEM,
    ENTITY_CATEGORY_DIAGNOSTIC,
    STATE_CLASS_TOTAL_INCREASING,
)

AUTO_LOAD = ["binary_sensor", "climate", "sensor", "switch", "text_sensor"]

CONF_INLINE = "inline"
CONF_DISPLAY_RX_PIN = "display_rx_pin"
CONF_MAIN_TX_PIN = "main_tx_pin"
CONF_BUS_RX_PIN = "bus_rx_pin"
CONF_FRIDGE = "fridge"
CONF_FREEZER = "freezer"
CONF_ICE_MAKER = "ice_maker"
CONF_KEY_INJECTION = "key_injection"
CONF_KEEP_CELSIUS = "keep_celsius"
CONF_DOOR_ALARM = "door_alarm"
CONF_FRIDGE_DOOR = "fridge_door"
CONF_FRIDGE_SETPOINT = "fridge_setpoint"
CONF_FREEZER_SETPOINT = "freezer_setpoint"
CONF_ICE_MAKER_ACTUAL = "ice_maker_actual"
CONF_UNIT = "temperature_unit"
CONF_PENDING = "pending_change"
CONF_MAIN_BUS_OK = "main_bus_ok"
CONF_DISPLAY_OK = "display_ok"
CONF_KEY = "key"
CONF_SCREEN = "screen"
CONF_ICONS_RAW = "icons_raw"
CONF_DIGITS_RAW = "digits_raw"
CONF_DISPLAY_CK_ERRORS = "display_checksum_errors"
CONF_BUS_CK_ERRORS = "bus_checksum_errors"

ns = cg.esphome_ns.namespace("samsung_rf_fridge")
SamsungFridge = ns.class_("SamsungFridge", cg.Component)
FridgeCompartment = ns.class_("FridgeCompartment", climate.Climate)
IceMakerSwitch = ns.class_("IceMakerSwitch", switch.Switch)
KeyInjectionSwitch = ns.class_("KeyInjectionSwitch", switch.Switch)

_diag_counter = sensor.sensor_schema(
    accuracy_decimals=0,
    state_class=STATE_CLASS_TOTAL_INCREASING,
    entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
    icon="mdi:alert-circle-outline",
)
_diag_text = text_sensor.text_sensor_schema(entity_category=ENTITY_CATEGORY_DIAGNOSTIC, icon="mdi:code-brackets")
_diag_conn = binary_sensor.binary_sensor_schema(
    device_class=DEVICE_CLASS_CONNECTIVITY,
    entity_category=ENTITY_CATEGORY_DIAGNOSTIC
)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(SamsungFridge),
        cv.Optional(CONF_INLINE, default=False): cv.boolean,
        cv.Optional(CONF_KEEP_CELSIUS, default=True): cv.boolean,
        cv.Optional(CONF_DISPLAY_RX_PIN, default=32): pins.internal_gpio_input_pin_number,
        cv.Optional(CONF_MAIN_TX_PIN, default=17): pins.internal_gpio_output_pin_number,
        cv.Optional(CONF_BUS_RX_PIN, default=16): pins.internal_gpio_input_pin_number,
        cv.Optional(CONF_FRIDGE): climate.climate_schema(FridgeCompartment, icon="mdi:fridge-bottom"),
        cv.Optional(CONF_FREEZER): climate.climate_schema(FridgeCompartment, icon="mdi:snowflake"),
        cv.Optional(CONF_ICE_MAKER): switch.switch_schema(
            IceMakerSwitch, icon="mdi:cube-outline", default_restore_mode="DISABLED"
        ),
        cv.Optional(CONF_KEY_INJECTION): switch.switch_schema(
            KeyInjectionSwitch,
            icon="mdi:gesture-tap",
            entity_category="config",
            default_restore_mode="ALWAYS_OFF",
        ),
        cv.Optional(CONF_DOOR_ALARM): binary_sensor.binary_sensor_schema(
            device_class=DEVICE_CLASS_PROBLEM, icon="mdi:fridge-alert"
        ),
        cv.Optional(CONF_FRIDGE_DOOR): binary_sensor.binary_sensor_schema(device_class=DEVICE_CLASS_DOOR),
        cv.Optional(CONF_FRIDGE_SETPOINT): sensor.sensor_schema(
            unit_of_measurement="°C", accuracy_decimals=0, icon="mdi:thermometer-check"
        ),
        cv.Optional(CONF_FREEZER_SETPOINT): sensor.sensor_schema(
            unit_of_measurement="°C", accuracy_decimals=0, icon="mdi:thermometer-check"
        ),
        cv.Optional(CONF_ICE_MAKER_ACTUAL): binary_sensor.binary_sensor_schema(icon="mdi:cube-outline"),
        cv.Optional(CONF_UNIT): text_sensor.text_sensor_schema(icon="mdi:temperature-celsius"),
        cv.Optional(CONF_PENDING): text_sensor.text_sensor_schema(icon="mdi:timer-sand"),
        cv.Optional(CONF_MAIN_BUS_OK): _diag_conn,
        cv.Optional(CONF_DISPLAY_OK): _diag_conn,
        cv.Optional(CONF_KEY): _diag_text,
        cv.Optional(CONF_SCREEN): _diag_text,
        cv.Optional(CONF_ICONS_RAW): _diag_text,
        cv.Optional(CONF_DIGITS_RAW): _diag_text,
        cv.Optional(CONF_DISPLAY_CK_ERRORS): _diag_counter,
        cv.Optional(CONF_BUS_CK_ERRORS): _diag_counter,
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_inline(config[CONF_INLINE]))
    cg.add(var.set_keep_celsius(config[CONF_KEEP_CELSIUS]))
    cg.add(var.set_pins(config[CONF_DISPLAY_RX_PIN], config[CONF_MAIN_TX_PIN], config[CONF_BUS_RX_PIN]))

    if CONF_FRIDGE in config:
        c = await climate.new_climate(config[CONF_FRIDGE])
        cg.add(c.set_name_tag("fridge"))
        cg.add(c.set_parent(var, 0))
        cg.add(var.set_fridge(c))
    if CONF_FREEZER in config:
        c = await climate.new_climate(config[CONF_FREEZER])
        cg.add(c.set_name_tag("freezer"))
        cg.add(c.set_parent(var, 1))
        cg.add(var.set_freezer(c))

    if CONF_ICE_MAKER in config:
        sw = await switch.new_switch(config[CONF_ICE_MAKER])
        cg.add(sw.set_parent(var))
        cg.add(var.set_ice_maker(sw))

    if CONF_KEY_INJECTION in config:
        sw = await switch.new_switch(config[CONF_KEY_INJECTION])
        cg.add(sw.set_parent(var))

    for key, setter, maker in (
        (CONF_DOOR_ALARM, "set_door_alarm_sensor", binary_sensor.new_binary_sensor),
        (CONF_FRIDGE_DOOR, "set_fridge_door_sensor", binary_sensor.new_binary_sensor),
        (CONF_FRIDGE_SETPOINT, "set_fridge_setpoint_sensor", sensor.new_sensor),
        (CONF_FREEZER_SETPOINT, "set_freezer_setpoint_sensor", sensor.new_sensor),
        (CONF_ICE_MAKER_ACTUAL, "set_ice_maker_actual_sensor", binary_sensor.new_binary_sensor),
        (CONF_UNIT, "set_unit_sensor", text_sensor.new_text_sensor),
        (CONF_PENDING, "set_pending_sensor", text_sensor.new_text_sensor),
        (CONF_MAIN_BUS_OK, "set_main_bus_ok_sensor", binary_sensor.new_binary_sensor),
        (CONF_DISPLAY_OK, "set_display_ok_sensor", binary_sensor.new_binary_sensor),
        (CONF_KEY, "set_key_sensor", text_sensor.new_text_sensor),
        (CONF_SCREEN, "set_screen_sensor", text_sensor.new_text_sensor),
        (CONF_ICONS_RAW, "set_icons_raw_sensor", text_sensor.new_text_sensor),
        (CONF_DIGITS_RAW, "set_digits_raw_sensor", text_sensor.new_text_sensor),
        (CONF_DISPLAY_CK_ERRORS, "set_display_ck_errors_sensor", sensor.new_sensor),
        (CONF_BUS_CK_ERRORS, "set_bus_ck_errors_sensor", sensor.new_sensor),
    ):
        if key in config:
            s = await maker(config[key])
            cg.add(getattr(var, setter)(s))
