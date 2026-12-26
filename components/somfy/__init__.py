"""Somfy RTS and io-homecontrol hubs with their remote slots.

The YAML holds the hardware and the hubs only.  Every remote (the virtual one
paired with a motor, its timing and the physical remotes it follows) lives in
NVS as a slot and is created, paired and linked on the node's web page; each
used slot is a cover entity.  This replaces the YAML `platform: somfy` covers
and the io-homecontrol manager with its Home Assistant actions.
"""

import os

import esphome.codegen as cg
import esphome.config_validation as cv
import esphome.final_validate as fv
from esphome.components import (
    cover,
    remote_base,
    remote_receiver,
    remote_transmitter,
    web_server_base,
)
from esphome.const import CONF_ID, CONF_TYPE, PLATFORM_ESP32
from esphome.core import CORE, ID, app_lists
from esphome.core.entity_helpers import register_device_class
from esphome.helpers import fnv1a_32bit_hash

CODEOWNERS = ["@LeonardPitzu"]
DEPENDENCIES = ["esp32"]
# cover: the slot entities.  button and text_sensor: headers the io-homecontrol
# cover still includes for its optional PROG/MY buttons and log sensor.
AUTO_LOAD = ["button", "cover", "text_sensor"]
MULTI_CONF = True

DOMAIN = "somfy"

somfy_ns = cg.esphome_ns.namespace("somfy")
SomfyRtsHub = somfy_ns.class_("SomfyRtsHub", cg.Component)
SomfyIohcHub = somfy_ns.class_("SomfyIohcHub", cg.Component)
SomfyRtsSlots = somfy_ns.class_("SomfyRtsSlots", cg.Component)
SomfyIohcSlots = somfy_ns.class_("SomfyIohcSlots", cg.Component)
SomfyCover = somfy_ns.class_("SomfyCover", cover.Cover, cg.Component)
SomfyIohcCover = somfy_ns.class_("SomfyIohcCover", cover.Cover, cg.Component)
SomfyWeb = somfy_ns.class_("SomfyWeb", cg.Component)
CoverType = somfy_ns.enum("CoverType", is_class=True)
Device = cg.esphome_ns.class_("Device")

CONF_REMOTE_TRANSMITTER = "remote_transmitter"
CONF_REMOTE_RECEIVER = "remote_receiver"
CONF_CC1101_ID = "cc1101_id"
CONF_FREQUENCY_1W = "frequency_1w"
CONF_SLOTS = "slots"
CONF_SLOTS_ID = "slots_id"
CONF_WEB_SERVER_BASE_ID = "web_server_base_id"
CONF_WEB_ID = "web_id"
CONF_SUB_DEVICES = "sub_devices"

# Cover types a slot may be (somfy_record.h CoverType, same order); each is
# published as the Home Assistant cover device class of the same name.
COVER_TYPES = [
    "shutter",
    "awning",
    "blind",
    "curtain",
    "shade",
    "garage",
    "gate",
    "door",
    "window",
]

TYPE_RTS = "rts"
TYPE_IOHC = "iohc"

# Shared with somfy_record.h (SLOTS_MAX).
SLOTS_MAX = 32
SLOTS_DEFAULT = 8

WEB_DATA_KEY = "somfy_web"


SLOTS_SCHEMA = {
    cv.Optional(CONF_SLOTS, default=SLOTS_DEFAULT): cv.int_range(min=0, max=SLOTS_MAX),
    # One Home Assistant device per slot instead of every cover on the node.
    # Off by default: switching it moves the covers to new devices in HA.
    cv.Optional(CONF_SUB_DEVICES, default=False): cv.boolean,
    # Every hub declares one; only the first hub with slots creates the page.
    cv.GenerateID(CONF_WEB_ID): cv.declare_id(SomfyWeb),
    cv.OnlyWith(CONF_WEB_SERVER_BASE_ID, "web_server_base"): cv.use_id(
        web_server_base.WebServerBase
    ),
}

RTS_HUB_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(SomfyRtsHub),
        cv.GenerateID(CONF_SLOTS_ID): cv.declare_id(SomfyRtsSlots),
        cv.Required(CONF_REMOTE_TRANSMITTER): cv.use_id(
            remote_transmitter.RemoteTransmitterComponent
        ),
        cv.Optional(CONF_REMOTE_RECEIVER): cv.use_id(
            remote_receiver.RemoteReceiverComponent
        ),
        **SLOTS_SCHEMA,
    }
).extend(cv.COMPONENT_SCHEMA)

IOHC_HUB_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(SomfyIohcHub),
        cv.GenerateID(CONF_SLOTS_ID): cv.declare_id(SomfyIohcSlots),
        cv.Required(CONF_CC1101_ID): cv.use_id(cg.Component),
        cv.Optional(CONF_FREQUENCY_1W, default="868.95MHz"): cv.All(
            cv.frequency, cv.float_range(min=860.0e6, max=870.0e6)
        ),
        **SLOTS_SCHEMA,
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


def validate_slots(config, hubs):
    """Slots need the web page, and one bank per protocol (they share NVS names)."""
    if config[CONF_SLOTS] == 0:
        return config
    if CONF_WEB_SERVER_BASE_ID not in config:
        raise cv.Invalid(
            f"'{CONF_SLOTS}' needs a 'web_server:' on this node: remotes are managed on its page"
        )
    same = [h for h in hubs if h[CONF_TYPE] == config[CONF_TYPE] and h[CONF_SLOTS] > 0]
    if len(same) > 1:
        raise cv.Invalid(
            f"only one {config[CONF_TYPE]} hub may have slots; set 'slots: 0' on the others"
        )
    return config


def _final_validate(config):
    return validate_slots(config, fv.full_config.get().get(DOMAIN, []))


FINAL_VALIDATE_SCHEMA = _final_validate


def _read_asset(path):
    # Frontend assets are embedded as C string literals; fail the build with a
    # clear message rather than emit an empty page if one is missing.
    try:
        with open(path, encoding="utf-8") as handle:
            return handle.read()
    except OSError as err:
        raise cv.Invalid(f"somfy: cannot read frontend asset {path}: {err}") from err


async def _web(config):
    """The node's one SomfyWeb, created by the first hub with slots."""
    web = CORE.data.get(WEB_DATA_KEY)
    if web is not None:
        return web
    web = cg.new_Pvariable(config[CONF_WEB_ID])
    await cg.register_component(web, {})
    wsb = await cg.get_variable(config[CONF_WEB_SERVER_BASE_ID])
    cg.add(web.set_web_server_base(wsb))
    # Embed the component-served frontend (repo-root webserver/) so the device
    # can point web_server's js_url/css_url at /somfy/app.js and
    # /somfy/style.css.  Read beside this file so it works both locally and
    # from a git package.
    web_dir = os.path.join(os.path.dirname(__file__), "..", "..", "webserver")
    cg.add(web.set_web_app_js(_read_asset(os.path.join(web_dir, "app.js"))))
    cg.add(web.set_web_style_css(_read_asset(os.path.join(web_dir, "style.css"))))
    CORE.data[WEB_DATA_KEY] = web
    return web


async def _slots_to_code(config, hub, cover_class):
    cg.add_define("USE_SOMFY_SLOTS")
    bank = cg.new_Pvariable(config[CONF_SLOTS_ID])
    await cg.register_component(bank, {})
    cg.add(bank.set_hub(hub))
    cg.add(bank.set_slot_count(config[CONF_SLOTS]))
    # The covers are configured by hand (create_slots), not through
    # setup_entity, so nothing else turns on device classes for them.
    cg.add_define("USE_ENTITY_DEVICE_CLASS")
    for cover_type in COVER_TYPES:
        cg.add(
            bank.set_device_class_index(
                getattr(CoverType, cover_type.upper()),
                register_device_class(cover_type),
            )
        )
    if config[CONF_SUB_DEVICES]:
        # Named from the slot record at boot (create_slots); codegen only
        # reserves one device per slot, as it does for the covers.
        cg.add_define("USE_DEVICES")
        for i in range(config[CONF_SLOTS]):
            device_id = ID(
                f"{config[CONF_SLOTS_ID].id}_device_{i}",
                is_declaration=True,
                type=Device,
            )
            device = cg.new_Pvariable(device_id)
            cg.add(device.set_device_id(fnv1a_32bit_hash(device_id.id)))
            app_lists.add_to_list("DEVICE", device)
            cg.add(bank.add_device(device))
    # ESPHome 2026.12+ builds the entity lists at codegen, so every slot gets
    # its cover here; create_slots() names the used ones from NVS at boot and
    # hides the rest.
    for i in range(config[CONF_SLOTS]):
        cover_id = ID(
            f"{config[CONF_SLOTS_ID].id}_cover_{i}",
            is_declaration=True,
            type=cover_class,
        )
        slot_cover = cg.new_Pvariable(cover_id)
        app_lists.add_entity("cover", slot_cover)
        CORE.register_platform_component("cover", slot_cover)
        cg.add(bank.add_cover(slot_cover))
    cg.add(bank.create_slots())
    web = await _web(config)
    cg.add(web.add_bank(bank))


async def to_code(config):
    typ = config[CONF_TYPE]
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    if typ == TYPE_RTS:
        cg.add_define("USE_SOMFY_RTS")
        tx = await cg.get_variable(config[CONF_REMOTE_TRANSMITTER])
        cg.add(var.set_remote_transmitter(tx))
        if CONF_REMOTE_RECEIVER in config:
            rx = await cg.get_variable(config[CONF_REMOTE_RECEIVER])
            cg.add(var.set_remote_receiver(rx))
            # The receiver's listener list is sized at codegen, so the hub
            # claims its place here instead of in setup().
            remote_base.add_listener(rx, var)

    elif typ == TYPE_IOHC:
        cg.add_define("USE_SOMFY_IOHC")
        # The slot covers follow linked physical remotes.
        cg.add_define("USE_SOMFY_IOHC_RX")
        cc1101 = await cg.get_variable(config[CONF_CC1101_ID])
        cg.add(var.set_cc1101(cc1101))
        cg.add(var.set_frequency_1w(config[CONF_FREQUENCY_1W]))

    if config[CONF_SLOTS] > 0:
        cover_class = SomfyCover if typ == TYPE_RTS else SomfyIohcCover
        await _slots_to_code(config, var, cover_class)
