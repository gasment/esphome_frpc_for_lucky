import gzip
from pathlib import Path

import esphome.codegen as cg
import esphome.config_validation as cv
import esphome.final_validate as fv
from esphome.components import binary_sensor, text_sensor
from esphome.const import CONF_ID, CONF_PASSWORD, CONF_PORT, CONF_USERNAME, PLATFORM_ESP32

DEPENDENCIES = [PLATFORM_ESP32]
AUTO_LOAD = ["network", "binary_sensor", "text_sensor"]
CODEOWNERS = []

frpc_ns = cg.esphome_ns.namespace("frpc")
FrpcComponent = frpc_ns.class_("FrpcComponent", cg.Component)

CONF_WEB_PORT = "web_port"
CONF_WEB_USERNAME = "web_username"
CONF_WEB_PASSWORD = "web_password"
CONF_WEB_TASK_STACK = "web_task_stack"
CONF_FRPC_TASK_STACK = "frpc_task_stack"
CONF_USE_PSRAM = "use_psram"
CONF_CONNECTION_STATUS = "connection_status"
CONF_CONNECTION_DURATION = "connection_duration"


def _final_validate_psram(config: dict) -> dict:
    if config.get(CONF_USE_PSRAM, False):
        full_config = fv.full_config.get()
        if full_config.get("psram") is None:
            raise cv.Invalid(
                "frpc: 'use_psram: true' requires the 'psram:' component to be "
                "enabled in the configuration"
            )
    return config

CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(FrpcComponent),
            cv.Optional(CONF_WEB_PORT, default=8080): cv.port,
            cv.Optional(CONF_WEB_USERNAME, default="admin"): cv.string_strict,
            cv.Required(CONF_WEB_PASSWORD): cv.string_strict,
            cv.Optional(CONF_WEB_TASK_STACK, default=8192): cv.int_range(min=4096, max=32768),
            cv.Optional(CONF_FRPC_TASK_STACK, default=12288): cv.int_range(min=8192, max=32768),
            cv.Optional(CONF_USE_PSRAM, default=False): cv.boolean,
            cv.Optional(CONF_CONNECTION_STATUS): binary_sensor.binary_sensor_schema(),
            cv.Optional(CONF_CONNECTION_DURATION): text_sensor.text_sensor_schema(),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    cv.only_on([PLATFORM_ESP32]),
    cv.only_with_framework(["esp-idf"]),
)

FINAL_VALIDATE_SCHEMA = _final_validate_psram


async def to_code(config):
    # Lucky's Go-based FRPS may negotiate TLS 1.3. Keep TLS 1.2 enabled as a
    # fallback, but add the ESP-IDF TLS 1.3 implementation to the ClientHello.
    from esphome.components.esp32 import add_idf_sdkconfig_option

    # Embed the web UI gzip-compressed in flash; the device only buffers the
    # ~4KB compressed payload instead of the ~12KB HTML source.
    web_html = Path(__file__).parent / "frpc_web.html"
    encoded = gzip.compress(web_html.read_bytes(), compresslevel=9, mtime=0)
    bytes_as_int = ", ".join(str(x) for x in encoded)
    cg.add_global(
        cg.RawExpression(
            f"extern constexpr uint8_t FRPC_WEB_GZ[{len(encoded)}] PROGMEM = {{{bytes_as_int}}}"
        )
    )
    cg.add_global(cg.RawExpression(f"extern constexpr size_t FRPC_WEB_GZ_SIZE = {len(encoded)}"))

    # TLS 1.3 depends on keeping the peer certificate. ESPHome disables this
    # by default to save RAM, so request the dependency explicitly.
    add_idf_sdkconfig_option("CONFIG_MBEDTLS_SSL_KEEP_PEER_CERTIFICATE", True)
    add_idf_sdkconfig_option("CONFIG_MBEDTLS_SSL_PROTO_TLS1_3", True)
    add_idf_sdkconfig_option("CONFIG_MBEDTLS_SSL_TLS1_3_COMPATIBILITY_MODE", True)
    add_idf_sdkconfig_option("CONFIG_MBEDTLS_SSL_TLS1_3_KEXM_EPHEMERAL", True)
    # Lucky/Go servers commonly present RSA certificates when negotiating
    # TLS 1.2. Make the corresponding ephemeral key-exchange suite explicit.
    add_idf_sdkconfig_option("CONFIG_MBEDTLS_KEY_EXCHANGE_ELLIPTIC_CURVE", True)
    add_idf_sdkconfig_option("CONFIG_MBEDTLS_KEY_EXCHANGE_ECDHE_RSA", True)

    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_web_port(config[CONF_WEB_PORT]))
    cg.add(var.set_web_username(config[CONF_WEB_USERNAME]))
    cg.add(var.set_web_password(config[CONF_WEB_PASSWORD]))
    cg.add(var.set_web_task_stack(config[CONF_WEB_TASK_STACK]))
    cg.add(var.set_frpc_task_stack(config[CONF_FRPC_TASK_STACK]))
    cg.add(var.set_use_psram(config[CONF_USE_PSRAM]))
    if CONF_CONNECTION_STATUS in config:
        sens = await binary_sensor.new_binary_sensor(config[CONF_CONNECTION_STATUS])
        cg.add(var.set_connection_status(sens))
    if CONF_CONNECTION_DURATION in config:
        sens = await text_sensor.new_text_sensor(config[CONF_CONNECTION_DURATION])
        cg.add(var.set_connection_duration(sens))
