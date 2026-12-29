"""HTTP client + DataUpdateCoordinator for tmallgenie-bridge.

The bridge exposes /api/reply with the latest command, the cloud reply text
and connection state.  We poll it and fire an event whenever a *new* reply
arrives, so automations can use an event trigger instead of polling state.
"""

from __future__ import annotations

import asyncio
import logging
from datetime import timedelta

import aiohttp

from homeassistant.core import HomeAssistant
from homeassistant.helpers.aiohttp_client import async_get_clientsession
from homeassistant.helpers.update_coordinator import DataUpdateCoordinator, UpdateFailed

from .const import (
    ATTR_LAST_COMMAND,
    ATTR_REPLY,
    DEFAULT_SCAN_INTERVAL,
    DOMAIN,
    EVENT_REPLY,
)

_LOGGER = logging.getLogger(__name__)
REQUEST_TIMEOUT = 10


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
    """Polls /api/reply and emits tmallgenie_bridge_reply on new text."""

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
        self._known_reply: str | None = None

    async def _async_update_data(self) -> dict:
        data = await self.api.async_get_reply()
        reply = data.get(ATTR_REPLY, "") or ""

        # Fire only when the reply text actually changes.  The bridge also
        # receives unsolicited cloud pushes (e.g. "现在是1点15分，我已联网"),
        # so attach last_command and let automations filter if needed.
        if reply and self._known_reply is not None and reply != self._known_reply:
            self.hass.bus.async_fire(
                EVENT_REPLY,
                {
                    "text": reply,
                    ATTR_LAST_COMMAND: data.get(ATTR_LAST_COMMAND, ""),
                    "reply_age_sec": data.get("reply_age_sec", -1),
                },
            )
        if reply:
            self._known_reply = reply
        return data
