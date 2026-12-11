"""Tests for the web_backup option: one hub serves the backup for the whole node."""

import esphome.config_validation as cv
import pytest
import somfy
from somfy import (
    CONF_WEB_BACKUP,
    CONF_WEB_BACKUP_ID,
    CONF_WEB_SERVER_BASE_ID,
    DOMAIN,
    validate_web_backup,
    web_backup_id,
)

RTS_HUB = {"id": "rts_hub", CONF_WEB_BACKUP: False}
IOHC_HUB = {
    "id": "iohc_hub",
    CONF_WEB_BACKUP: True,
    CONF_WEB_BACKUP_ID: "somfy_web_backup",
    CONF_WEB_SERVER_BASE_ID: "web_server_base_id",
}


class TestValidateWebBackup:
    def test_off_needs_nothing(self):
        assert validate_web_backup(RTS_HUB, [RTS_HUB]) is RTS_HUB

    def test_on_with_web_server(self):
        assert validate_web_backup(IOHC_HUB, [RTS_HUB, IOHC_HUB]) is IOHC_HUB

    def test_on_without_web_server(self):
        hub = {k: v for k, v in IOHC_HUB.items() if k != CONF_WEB_SERVER_BASE_ID}
        with pytest.raises(cv.Invalid, match="requires a 'web_server:'"):
            validate_web_backup(hub, [hub])

    def test_on_two_hubs(self):
        second = dict(IOHC_HUB, id="rts_hub")
        with pytest.raises(cv.Invalid, match="one somfy hub only"):
            validate_web_backup(IOHC_HUB, [second, IOHC_HUB])


class TestWebBackupId:
    def test_none_without_web_backup(self, monkeypatch):
        monkeypatch.setattr(somfy.CORE, "config", {DOMAIN: [RTS_HUB]}, raising=False)
        assert web_backup_id() is None

    def test_found_on_any_hub(self, monkeypatch):
        monkeypatch.setattr(somfy.CORE, "config", {DOMAIN: [RTS_HUB, IOHC_HUB]}, raising=False)
        assert web_backup_id() == "somfy_web_backup"
