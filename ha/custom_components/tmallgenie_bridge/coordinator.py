"""HTTP client + DataUpdateCoordinator for tmallgenie-bridge.

The bridge exposes /api/reply with the latest command, the cloud reply text,
a monotonic reply_seq and connection state. We poll it and fire an event
(and a logbook entry) whenever a *new* reply arrives.

The cloud can answer two consecutive commands with exactly the same text
(e.g. asking the time twice in the same minute). Deduping on the text would
silently swallow the second reply, so we dedupe on reply_seq instead.
"""

from __future__ import annotations

import asyncio
import logging
from datetime import timedelta

import aiohttp

from homeassistant.const import EVENT_LOGBOOK_ENTRY
from homeassistant.core import HomeAssistant
from homeassistant.helpers.aiohttp_client import async_get_clientsession
from homeassistant.helpers.update_coordinator import DataUpdateCoordinator, UpdateFailed

from .const import (
    ATTR_LAST_COMMAND,
    ATTR_REPLY,
    ATTR_REPLY_SEQ,
    DEFAULT_SCAN_INTERVAL,
    DOMAIN,
    EVENT_REPLY,
)

_LOGGER = logging.getLogger(__name__)
REQUEST_TIMEOUT = 10

# logbook_entry payload keys (homeassistant.components.logbook.const)
LOGBOOK_NAME = "name"
LOGBOOK_MESSAGE = "message"
LOGBOOK_DOMAIN = "domain"
LOGBOOK_ENTITY_ID = "entity_id"
REPLY_ENTITY_ID = "sensor.genie_reply"
LOGBOOK_ENTRY_NAME = "天猫精灵回复"


class GenieBridgeApi:
    """Thin async wrapper around the bridge's HTTP API (no external deps)."""

    def __init__(self, hass: HomeAssistant, host: str, port: int, token: str) -> None:
        self._session = async_get_clientsession(hass)
        self._base = f"http://{host}:{port}"
        self._headers = {"X-Genie-Token": token} if token else {}

    async def _request(self, method: str, path: str, json_data=None) -> dict:
        timeout = aiohttp.ClientTimeout(total=REQUEST_TIMEOUT)
        try:
            async with self._session.request(
                method,
                self._base + path,
                headers=self._headers,
                json=json_data,
                timeout=timeout,
            ) as resp:
                resp.raise_for_status()
                return await resp.json(content_type=None)
        except (aiohttp.ClientError, asyncio.TimeoutError) as err:
            raise UpdateFailed(f"bridge request {path} failed: {err}") from err

    async def async_get_reply(self) -> dict:
        return await self._request("GET", "/api/reply")

    async def async_get_health(self) -> dict:
        return await self._request("GET", "/health")

    async def async_say(self, text: str) -> dict:
        return await self._request("POST", "/say", {"text": text})


class GenieBridgeCoordinator(DataUpdateCoordinator):
    """Polls /api/reply and emits tmallgenie_bridge_reply on every new reply."""

    def __init__(
        self,
        hass: HomeAssistant,
        api: GenieBridgeApi,
        scan_interval: int = DEFAULT_SCAN_INTERVAL,
    ) -> None:
        super().__init__(
            hass,
            _LOGGER,
            name=DOMAIN,
            update_interval=timedelta(seconds=max(1, scan_interval)),
        )
        self.api = api
        # None = first refresh; do not announce a reply that predates HA start.
        self._known_reply_seq: int | None = None

    async def _async_update_data(self) -> dict:
        data = await self.api.async_get_reply()
        reply = data.get(ATTR_REPLY, "") or ""
        seq = data.get(ATTR_REPLY_SEQ)

        is_new = (
            bool(reply)
            and self._known_reply_seq is not None
            and seq is not None
            and seq != self._known_reply_seq
        )
        if seq is not None:
            self._known_reply_seq = seq

        if is_new:
            # Event: automations can react even when the text is unchanged.
            self.hass.bus.async_fire(
                EVENT_REPLY,
                {
                    "text": reply,
                    ATTR_LAST_COMMAND: data.get(ATTR_LAST_COMMAND, ""),
                    "reply_age_sec": data.get("reply_age_sec", -1),
                    ATTR_REPLY_SEQ: seq,
                },
            )
            # Logbook entry: sensor.genie_reply state is unchanged when the
            # cloud repeats the same text, so HA would show nothing in 活动记录.
            # An explicit logbook_entry event is recorded every single time.
            self.hass.bus.async_fire(
                EVENT_LOGBOOK_ENTRY,
                {
                    LOGBOOK_NAME: LOGBOOK_ENTRY_NAME,
                    LOGBOOK_MESSAGE: reply,
                    LOGBOOK_DOMAIN: DOMAIN,
                    LOGBOOK_ENTITY_ID: REPLY_ENTITY_ID,
                },
            )
        return data
