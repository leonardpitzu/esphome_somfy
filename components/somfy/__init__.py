"""Somfy RTS and io-homecontrol hubs with their remote slots.

The YAML holds the hardware and the hubs only.  Every remote (the virtual one
paired with a motor, its timing and the physical remotes it follows) lives in
NVS as a slot and is created, paired and linked on the node's web page; each
used slot is a cover entity.  This replaces the YAML `platform: somfy` covers
and the io-homecontrol manager with its Home Assistant actions.

`migrate:` (RTS only, temporary) moves existing YAML covers into slots once,
keeping their rolling-code counters where they are.
"""

import os
import re

import esphome.codegen as cg
import esphome.config_validation as cv
import esphome.final_validate as fv
from esphome.components import (
    remote_base,
    remote_receiver,
    remote_transmitter,
    web_server_base,
)
from esphome.const import (
    CONF_CLOSE_DURATION,
    CONF_ID,
    CONF_OPEN_DURATION,
    CONF_TYPE,
    PLATFORM_ESP32,
)
from esphome.core import CORE
from esphome.core.entity_helpers import register_device_class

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
SomfyWeb = somfy_ns.class_("SomfyWeb", cg.Component)

CONF_REMOTE_TRANSMITTER = "remote_transmitter"
CONF_REMOTE_RECEIVER = "remote_receiver"
CONF_CC1101_ID = "cc1101_id"
CONF_FREQUENCY_1W = "frequency_1w"
CONF_SLOTS = "slots"
CONF_SLOTS_ID = "slots_id"
CONF_MIGRATE = "migrate"
CONF_SLOT = "slot"
CONF_LABEL = "label"
CONF_REMOTE_CODE = "remote_code"
CONF_STORAGE_NAMESPACE = "storage_namespace"
CONF_STORAGE_KEY = "storage_key"
CONF_REPEAT_COMMAND_COUNT = "repeat_command_count"
CONF_REMOTES = "remotes"
CONF_WEB_SERVER_BASE_ID = "web_server_base_id"
CONF_WEB_ID = "web_id"

TYPE_RTS = "rts"
TYPE_IOHC = "iohc"

# Limits shared with somfy_record.h (SLOTS_MAX, SLOT_LABEL_MAX, ...).
SLOTS_MAX = 32
SLOTS_DEFAULT = 8
SLOT_LABEL_MAX = 31
SLOT_MAX_REMOTES = 8
NVS_NAME_MAX = 15
REMOTE_ID_MAX = 0xFFFFFF
REPEAT_COUNT_MAX = 20
DURATION_MIN = "1s"
DURATION_MAX = "600s"
# Label characters the CSV backup cannot carry unquoted, plus control characters.
LABEL_FORBIDDEN = re.compile(r'[,"\\\x00-\x1f\x7f]')

WEB_DATA_KEY = "somfy_web"


def validate_label(value):
    """A slot label: the entity name, 1..31 bytes, CSV-safe."""
    value = cv.string_strict(value)
    size = len(value.encode("utf-8"))
    if not 1 <= size <= SLOT_LABEL_MAX:
        raise cv.Invalid(f"label must be 1 to {SLOT_LABEL_MAX} bytes")
    if value != value.strip():
        raise cv.Invalid("label must not start or end with a space")
    if LABEL_FORBIDDEN.search(value):
        raise cv.Invalid("label must not contain commas, quotes, backslashes or control characters")
    return value


def validate_nvs_name(value):
    value = cv.string_strict(value)
    if not 1 <= len(value) <= NVS_NAME_MAX:
        raise cv.Invalid(f"NVS names are 1 to {NVS_NAME_MAX} characters")
    return value


def validate_remote_id(value):
    value = cv.hex_uint32_t(value)
    if not 1 <= value <= REMOTE_ID_MAX:
        raise cv.Invalid("a remote id is 24 bits and not zero")
    return value


MIGRATE_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_SLOT): cv.int_range(min=0, max=SLOTS_MAX - 1),
        cv.Required(CONF_LABEL): validate_label,
        cv.Required(CONF_REMOTE_CODE): validate_remote_id,
        cv.Required(CONF_STORAGE_KEY): validate_nvs_name,
        cv.Optional(CONF_STORAGE_NAMESPACE, default="somfy"): validate_nvs_name,
        cv.Required(CONF_OPEN_DURATION): cv.All(
            cv.positive_time_period_milliseconds,
            cv.Range(min=cv.TimePeriod(seconds=1), max=cv.TimePeriod(seconds=600)),
        ),
        cv.Required(CONF_CLOSE_DURATION): cv.All(
            cv.positive_time_period_milliseconds,
            cv.Range(min=cv.TimePeriod(seconds=1), max=cv.TimePeriod(seconds=600)),
        ),
        cv.Optional(CONF_REPEAT_COMMAND_COUNT, default=4): cv.int_range(
            min=1, max=REPEAT_COUNT_MAX
        ),
        cv.Optional(CONF_REMOTES, default=[]): cv.All(
            cv.ensure_list(validate_remote_id), cv.Length(max=SLOT_MAX_REMOTES)
        ),
    }
)


def validate_migrations(config):
    """Unique slot, id, counter and label; every slot inside the bank."""
    entries = config.get(CONF_MIGRATE, [])
    for field, what in (
        (CONF_SLOT, "slot"),
        (CONF_REMOTE_CODE, "remote_code"),
        (CONF_LABEL, "label"),
    ):
        values = [entry[field] for entry in entries]
        if len(values) != len(set(values)):
            raise cv.Invalid(f"migrate: every entry needs its own {what}")
    counters = [(e[CONF_STORAGE_NAMESPACE], e[CONF_STORAGE_KEY]) for e in entries]
    if len(counters) != len(set(counters)):
        raise cv.Invalid("migrate: every entry needs its own storage_key")
    for entry in entries:
        if entry[CONF_SLOT] >= config[CONF_SLOTS]:
            raise cv.Invalid(
                f"migrate: slot {entry[CONF_SLOT]} is outside the {config[CONF_SLOTS]} slots"
            )
        if entry[CONF_REMOTE_CODE] in entry[CONF_REMOTES]:
            raise cv.Invalid("migrate: a slot cannot follow its own remote_code")
    return config


SLOTS_SCHEMA = {
    cv.Optional(CONF_SLOTS, default=SLOTS_DEFAULT): cv.int_range(min=0, max=SLOTS_MAX),
    # Every hub declares one; only the first hub with slots creates the page.
    cv.GenerateID(CONF_WEB_ID): cv.declare_id(SomfyWeb),
    cv.OnlyWith(CONF_WEB_SERVER_BASE_ID, "web_server_base"): cv.use_id(
        web_server_base.WebServerBase
    ),
}

RTS_HUB_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(SomfyRtsHub),
            cv.GenerateID(CONF_SLOTS_ID): cv.declare_id(SomfyRtsSlots),
            cv.Required(CONF_REMOTE_TRANSMITTER): cv.use_id(
                remote_transmitter.RemoteTransmitterComponent
            ),
            cv.Optional(CONF_REMOTE_RECEIVER): cv.use_id(
                remote_receiver.RemoteReceiverComponent
            ),
            cv.Optional(CONF_MIGRATE, default=[]): cv.ensure_list(MIGRATE_SCHEMA),
            **SLOTS_SCHEMA,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    validate_migrations,
)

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
        if config.get(CONF_MIGRATE):
            raise cv.Invalid(f"'{CONF_MIGRATE}' needs '{CONF_SLOTS}' above 0")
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


async def _slots_to_code(config, hub):
    cg.add_define("USE_SOMFY_SLOTS")
    bank = cg.new_Pvariable(config[CONF_SLOTS_ID])
    await cg.register_component(bank, {})
    cg.add(bank.set_hub(hub))
    cg.add(bank.set_slot_count(config[CONF_SLOTS]))
    cg.add(bank.set_device_class_index(register_device_class("shutter")))
    for entry in config.get(CONF_MIGRATE, []):
        cg.add(
            bank.add_migration(
                entry[CONF_SLOT],
                entry[CONF_LABEL],
                entry[CONF_REMOTE_CODE],
                entry[CONF_STORAGE_NAMESPACE],
                entry[CONF_STORAGE_KEY],
                entry[CONF_OPEN_DURATION].total_milliseconds,
                entry[CONF_CLOSE_DURATION].total_milliseconds,
                entry[CONF_REPEAT_COMMAND_COUNT],
                cg.std_vector.template(cg.uint32)(entry[CONF_REMOTES]),
            )
        )
    # Slot covers are registered during the generated setup(), before
    # App.setup(); reserve their entity places here.
    for _ in range(config[CONF_SLOTS]):
        CORE.register_platform_component("cover", bank)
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
        await _slots_to_code(config, var)
