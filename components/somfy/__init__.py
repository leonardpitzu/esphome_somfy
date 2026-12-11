import os

import esphome.codegen as cg
import esphome.config_validation as cv
import esphome.final_validate as fv
from esphome.components import (
    remote_base,
    remote_receiver,
    remote_transmitter,
    web_server_base,
)
from esphome.const import CONF_ID, CONF_TYPE, PLATFORM_ESP32
from esphome.core import CORE

CODEOWNERS = ["@LeonardPitzu"]
DEPENDENCIES = ["esp32"]
# RX state synchronisation publishes a detected-remote sensor when configured,
# and the same RX implementation is also used to model a native MY recall. Load
# the lightweight text_sensor base unconditionally so every valid combination
# of those optional fields has its C++ headers available.
AUTO_LOAD = ["button", "text_sensor"]
MULTI_CONF = True

DOMAIN = "somfy"

somfy_ns = cg.esphome_ns.namespace("somfy")
SomfyRtsHub = somfy_ns.class_("SomfyRtsHub", cg.Component)
SomfyIohcHub = somfy_ns.class_("SomfyIohcHub", cg.Component)
SomfyWebBackup = somfy_ns.class_("SomfyWebBackup", cg.Component)

CONF_REMOTE_TRANSMITTER = "remote_transmitter"
CONF_REMOTE_RECEIVER = "remote_receiver"
CONF_CC1101_ID = "cc1101_id"
CONF_FREQUENCY_1W = "frequency_1w"
# Opt-in web-server backup/restore and the component-served frontend, as in
# esphome_nice and esphome_electra.  Set on one hub, it covers every somfy
# cover and the io-homecontrol manager on the node.  It needs a web_server; the
# WebServerBase id is picked up automatically when one exists.
CONF_WEB_BACKUP = "web_backup"
CONF_WEB_BACKUP_ID = "web_backup_id"
CONF_WEB_SERVER_BASE_ID = "web_server_base_id"

TYPE_RTS = "rts"
TYPE_IOHC = "iohc"

WEB_BACKUP_SCHEMA = {
    cv.Optional(CONF_WEB_BACKUP, default=False): cv.boolean,
    cv.GenerateID(CONF_WEB_BACKUP_ID): cv.declare_id(SomfyWebBackup),
    cv.OnlyWith(CONF_WEB_SERVER_BASE_ID, "web_server_base"): cv.use_id(
        web_server_base.WebServerBase
    ),
}

RTS_HUB_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(SomfyRtsHub),
        cv.Required(CONF_REMOTE_TRANSMITTER): cv.use_id(
            remote_transmitter.RemoteTransmitterComponent
        ),
        cv.Optional(CONF_REMOTE_RECEIVER): cv.use_id(
            remote_receiver.RemoteReceiverComponent
        ),
        **WEB_BACKUP_SCHEMA,
    }
).extend(cv.COMPONENT_SCHEMA)

IOHC_HUB_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(SomfyIohcHub),
        cv.Required(CONF_CC1101_ID): cv.use_id(cg.Component),
        cv.Optional(CONF_FREQUENCY_1W, default="868.95MHz"): cv.All(
            cv.frequency, cv.float_range(min=860.0e6, max=870.0e6)
        ),
        **WEB_BACKUP_SCHEMA,
    }
).extend(cv.COMPONENT_SCHEMA)

CONFIG_SCHEMA = cv.All(
    cv.typed_schema(
        {
            TYPE_RTS: RTS_HUB_SCHEMA,
            TYPE_IOHC: IOHC_HUB_SCHEMA,
        },
    ),
    cv.only_on([PLATFORM_ESP32]),
)



def validate_web_backup(config, hubs):
    """web_backup needs a web_server and may be set on one hub only."""
    if not config.get(CONF_WEB_BACKUP):
        return config
    if CONF_WEB_SERVER_BASE_ID not in config:
        raise cv.Invalid(f"'{CONF_WEB_BACKUP}' requires a 'web_server:' on this node")
    if sum(1 for hub in hubs if hub.get(CONF_WEB_BACKUP)) > 1:
        raise cv.Invalid(
            f"'{CONF_WEB_BACKUP}' may be set on one somfy hub only; "
            "it already covers every somfy cover on the node"
        )
    return config


def _final_validate(config):
    return validate_web_backup(config, fv.full_config.get().get(DOMAIN, []))


FINAL_VALIDATE_SCHEMA = _final_validate


def web_backup_id():
    """The node's SomfyWebBackup id, or None without web_backup.

    Covers and the manager register with it from their own to_code."""
    for hub in CORE.config.get(DOMAIN, []):
        if hub.get(CONF_WEB_BACKUP):
            return hub[CONF_WEB_BACKUP_ID]
    return None


def _read_asset(path):
    # Frontend assets are embedded as C string literals; fail the build with a
    # clear message rather than emit an empty page if one is missing.
    try:
        with open(path, encoding="utf-8") as handle:
            return handle.read()
    except OSError as err:
        raise cv.Invalid(
            f"web_backup: cannot read frontend asset {path}: {err}"
        ) from err


async def _web_backup_to_code(config):
    backup = cg.new_Pvariable(config[CONF_WEB_BACKUP_ID])
    await cg.register_component(backup, {})
    cg.add_define("USE_SOMFY_WEB_BACKUP")
    wsb = await cg.get_variable(config[CONF_WEB_SERVER_BASE_ID])
    cg.add(backup.set_web_server_base(wsb))
    # Embed the component-served frontend (repo-root webserver/) so the device
    # can point web_server's js_url/css_url at /somfy/app.js and
    # /somfy/style.css.  Read beside this file so it works both locally and
    # from a git package.
    web_dir = os.path.join(os.path.dirname(__file__), "..", "..", "webserver")
    cg.add(backup.set_web_app_js(_read_asset(os.path.join(web_dir, "app.js"))))
    cg.add(backup.set_web_style_css(_read_asset(os.path.join(web_dir, "style.css"))))


async def to_code(config):
    typ = config[CONF_TYPE]

    if typ == TYPE_RTS:
        var = cg.new_Pvariable(config[CONF_ID])
        await cg.register_component(var, config)
        cg.add_define("USE_SOMFY_RTS")

        tx = await cg.get_variable(config[CONF_REMOTE_TRANSMITTER])
        cg.add(var.set_remote_transmitter(tx))

        if CONF_REMOTE_RECEIVER in config:
            rx = await cg.get_variable(config[CONF_REMOTE_RECEIVER])
            cg.add(var.set_remote_receiver(rx))
            # Since ESPHome 2026.10 the receiver's listener list is sized at
            # codegen, so the hub must claim its slot here instead of in setup().
            add_listener = getattr(remote_base, "add_listener", None)
            if add_listener is not None:
                add_listener(rx, var)
            else:
                cg.add(rx.register_listener(var))

    elif typ == TYPE_IOHC:
        var = cg.new_Pvariable(config[CONF_ID])
        await cg.register_component(var, config)

        cc1101 = await cg.get_variable(config[CONF_CC1101_ID])
        cg.add(var.set_cc1101(cc1101))
        cg.add(var.set_frequency_1w(config[CONF_FREQUENCY_1W]))
        cg.add_define("USE_SOMFY_IOHC")

    if config[CONF_WEB_BACKUP]:
        await _web_backup_to_code(config)
