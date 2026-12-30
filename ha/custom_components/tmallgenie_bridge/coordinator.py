"""HTTP client + DataUpdateCoordinator for tmallgenie-bridge.

The bridge exposes /api/reply with the latest command, the cloud reply text,
a monotonic reply_seq, a short reply history and connection state. We poll it
and fire an event (and a logbook entry) for EVERY new reply.

Two mechanisms otherwise hide replies:
  * the cloud can answer two consecutive commands with identical text
    (e.g. asking the time twice in the same minute), so text comparison wins
    nothing;
  * two replies can arrive inside one poll interval, so looking only at the
    latest seq would merge them into one.
The bridge keeps a ring buffer of recent replies; we walk every unseen seq.
"""

from __future__ import annotations

import asyncio
import logging
import time
from datetime import timedelta

import aiohttp

from homeassistant.const import EVENT_LOGBOOK_ENTRY
from homeassistant.core import HomeAssistant
from homeassistant.helpers.aiohttp_client import async_get_clientsession
from homeassistant.helpers.update_coordinator import DataUpdateCoordinator, UpdateFailed

from .const import (
    ATTR_LAST_COMMAND,
    ATTR_REPLIES,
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
        seq = data.get(ATTR_REPLY_SEQ)
        replies = data.get(ATTR_REPLIES)
        if not isinstance(replies, list):
            # Older bridge without history: fall back to a single snapshot.
            replies = (
                [{"seq": seq, "text": data.get(ATTR_REPLY, ""), "ts": None}]
                if seq is not None
                else []
            )

        if self._known_reply_seq is None:
            self._known_reply_seq = max(
                [r.get("seq", 0) for r in replies if isinstance(r, dict)]
                or [seq or 0]
            )
            return data

        for item in sorted(
            (r for r in replies if isinstance(r, dict)),
            key=lambda r: r.get("seq", 0) or 0,
        ):
            item_seq = item.get("seq")
            text = item.get("text") or ""
            if item_seq is None or not text or item_seq <= self._known_reply_seq:
                continue
            self._known_reply_seq = item_seq

            ts = item.get("ts")
            age = max(0, int(time.time() - ts)) if isinstance(ts, (int, float)) else -1
            self.hass.bus.async_fire(
                EVENT_REPLY,
                {
                    "text": text,
                    ATTR_LAST_COMMAND: data.get(ATTR_LAST_COMMAND, ""),
                    "reply_age_sec": age,
                    ATTR_REPLY_SEQ: item_seq,
                },
            )
            # sensor.genie_reply state does not change when the cloud repeats
            # the same text, so HA would show nothing in 活动记录 without this.
            self.hass.bus.async_fire(
                EVENT_LOGBOOK_ENTRY,
                {
                    LOGBOOK_NAME: LOGBOOK_ENTRY_NAME,
                    LOGBOOK_MESSAGE: text,
                    LOGBOOK_DOMAIN: DOMAIN,
                    LOGBOOK_ENTITY_ID: REPLY_ENTITY_ID,
                },
            )
        return data
