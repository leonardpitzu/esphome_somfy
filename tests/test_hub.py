"""Validators of the hub schema: slot labels, NVS names, remote ids, the
migrate: block and the slots/web_server rules."""

import esphome.config_validation as cv
import pytest
import somfy


def entry(**overrides):
    base = {
        "slot": 0,
        "label": "Rex Room",
        "remote_code": 0x123456,
        "storage_namespace": "somfy",
        "storage_key": "KeyRex",
        "remotes": [],
    }
    base.update(overrides)
    return base


def hub(**overrides):
    base = {"type": "rts", "slots": 8, "migrate": [], "web_server_base_id": "wsb"}
    base.update(overrides)
    return base


# ----- labels -----


@pytest.mark.parametrize("label", ["Study", "Patio Door", "Küche", "A" * 31])
def test_label_accepts_entity_names(label):
    assert somfy.validate_label(label) == label


@pytest.mark.parametrize(
    "label",
    ["", "A" * 32, " lead", "trail ", "a,b", 'say "hi"', "back\\slash", "tab\there"],
)
def test_label_refuses_what_the_csv_or_entity_cannot_carry(label):
    with pytest.raises(cv.Invalid):
        somfy.validate_label(label)


def test_label_limit_counts_bytes_not_characters():
    with pytest.raises(cv.Invalid):
        somfy.validate_label("ü" * 16)  # 32 bytes


# ----- NVS names and ids -----


def test_nvs_name_is_one_to_fifteen_characters():
    assert somfy.validate_nvs_name("KeyWindow01") == "KeyWindow01"
    for bad in ("", "K" * 16):
        with pytest.raises(cv.Invalid):
            somfy.validate_nvs_name(bad)


def test_remote_id_is_24_bit_and_not_zero():
    assert somfy.validate_remote_id("0x123456") == 0x123456
    assert somfy.validate_remote_id(0xFFFFFF) == 0xFFFFFF
    for bad in (0, 0x1000000):
        with pytest.raises(cv.Invalid):
            somfy.validate_remote_id(bad)


# ----- migrate: -----


def test_migrations_pass_when_everything_is_unique():
    config = hub(
        migrate=[
            entry(),
            entry(slot=1, label="Other", remote_code=0x123457, storage_key="KeyOther", remotes=[0x1]),
        ]
    )
    assert somfy.validate_migrations(config) is config


@pytest.mark.parametrize(
    "second",
    [
        entry(label="Other", remote_code=0x2, storage_key="K2"),  # same slot
        entry(slot=1, label="Other", storage_key="K2"),  # same remote_code
        entry(slot=1, remote_code=0x2, storage_key="K2"),  # same label
        entry(slot=1, label="Other", remote_code=0x2),  # same counter
    ],
)
def test_migrations_refuse_duplicates(second):
    with pytest.raises(cv.Invalid):
        somfy.validate_migrations(hub(migrate=[entry(), second]))


def test_same_key_in_another_namespace_is_a_different_counter():
    second = entry(slot=1, label="Other", remote_code=0x2, storage_namespace="other")
    somfy.validate_migrations(hub(migrate=[entry(), second]))


def test_migration_slot_must_be_inside_the_bank():
    with pytest.raises(cv.Invalid):
        somfy.validate_migrations(hub(slots=2, migrate=[entry(slot=2)]))


def test_migration_cannot_follow_its_own_remote():
    with pytest.raises(cv.Invalid):
        somfy.validate_migrations(hub(migrate=[entry(remotes=[0x123456])]))


# ----- slots and the web page -----


def test_slots_need_a_web_server():
    config = hub()
    del config["web_server_base_id"]
    with pytest.raises(cv.Invalid):
        somfy.validate_slots(config, [config])


def test_no_slots_needs_no_web_server_but_refuses_migrate():
    config = {"type": "rts", "slots": 0, "migrate": []}
    assert somfy.validate_slots(config, [config]) is config
    config["migrate"] = [entry()]
    with pytest.raises(cv.Invalid):
        somfy.validate_slots(config, [config])


def test_one_bank_per_protocol():
    first, second = hub(), hub()
    with pytest.raises(cv.Invalid):
        somfy.validate_slots(first, [first, second])
    second["slots"] = 0
    assert somfy.validate_slots(first, [first, second]) is first


def test_rts_and_iohc_banks_live_side_by_side():
    rts, iohc = hub(), hub(type="iohc")
    assert somfy.validate_slots(rts, [rts, iohc]) is rts


def test_limits_match_the_cpp_record():
    record_h = (somfy.os.path.join(somfy.os.path.dirname(somfy.__file__), "somfy_record.h"))
    with open(record_h, encoding="utf-8") as handle:
        source = handle.read()
    for name in ("SLOTS_MAX", "SLOT_LABEL_MAX", "SLOT_MAX_REMOTES", "NVS_NAME_MAX", "REPEAT_COUNT_MAX"):
        value = getattr(somfy, name)
        assert f"{name} = {value}" in source or f"{name} = 0x{value:X}" in source, name
