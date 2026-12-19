"""Validators of the hub schema: the slots/web_server rules."""

import esphome.config_validation as cv
import pytest
import somfy


def hub(**overrides):
    base = {"type": "rts", "slots": 8, "web_server_base_id": "wsb"}
    base.update(overrides)
    return base


# ----- slots and the web page -----


def test_slots_need_a_web_server():
    config = hub()
    del config["web_server_base_id"]
    with pytest.raises(cv.Invalid):
        somfy.validate_slots(config, [config])


def test_no_slots_needs_no_web_server():
    config = {"type": "rts", "slots": 0}
    assert somfy.validate_slots(config, [config]) is config


def test_one_bank_per_protocol():
    first, second = hub(), hub()
    with pytest.raises(cv.Invalid):
        somfy.validate_slots(first, [first, second])
    second["slots"] = 0
    assert somfy.validate_slots(first, [first, second]) is first


def test_rts_and_iohc_banks_live_side_by_side():
    rts, iohc = hub(), hub(type="iohc")
    assert somfy.validate_slots(rts, [rts, iohc]) is rts


def test_slot_limit_matches_the_cpp_record():
    record_h = somfy.os.path.join(somfy.os.path.dirname(somfy.__file__), "somfy_record.h")
    with open(record_h, encoding="utf-8") as handle:
        source = handle.read()
    assert f"SLOTS_MAX = {somfy.SLOTS_MAX}" in source


def test_cover_types_match_the_cpp_enum():
    """COVER_TYPES is indexed by somfy_record.h CoverType: same names, same order."""
    record_h = somfy.os.path.join(somfy.os.path.dirname(somfy.__file__), "somfy_record.h")
    with open(record_h, encoding="utf-8") as handle:
        source = handle.read()
    for index, name in enumerate(somfy.COVER_TYPES):
        assert f"{name.upper()} = {index}," in source
    assert f"COVER_TYPE_COUNT = {len(somfy.COVER_TYPES)};" in source


def test_cover_types_match_the_page():
    app_js = somfy.os.path.join(
        somfy.os.path.dirname(somfy.__file__), "..", "..", "webserver", "app.js"
    )
    with open(app_js, encoding="utf-8") as handle:
        source = handle.read()
    listed = ", ".join(f'"{name}"' for name in somfy.COVER_TYPES)
    assert f"var COVER_TYPES = [{listed}];" in source


def test_page_forwards_every_form_field():
    """The web handler only passes listed parameters to the bank: the form's
    fields, cover_type included, must all be listed."""
    web_cpp = somfy.os.path.join(somfy.os.path.dirname(somfy.__file__), "somfy_web.cpp")
    with open(web_cpp, encoding="utf-8") as handle:
        source = handle.read()
    listed = source.split("SLOT_PARAMS[] = {", 1)[1].split("};", 1)[0]
    for name in ("label", "cover_type", "open_ms", "close_ms", "repeat", "counter"):
        assert f'"{name}"' in listed
