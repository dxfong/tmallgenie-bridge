"""Config flow for TmallGenie Bridge (UI: 设置 → 设备与服务 → 添加集成)."""

from __future__ import annotations

import asyncio
from typing import Any

import voluptuous as vol

from homeassistant import config_entries
from homeassistant.const import CONF_HOST, CONF_PORT
from homeassistant.helpers.aiohttp_client import async_get_clientsession

from .const import (
    CONF_SCAN_INTERVAL,
    CONF_TOKEN,
    DEFAULT_HOST,
    DEFAULT_PORT,
    DEFAULT_SCAN_INTERVAL,
    DEFAULT_TOKEN,
    DOMAIN,
)


class TmallGenieBridgeConfigFlow(config_entries.ConfigFlow, domain=DOMAIN):
    """Handle a config flow."""

    VERSION = 1

    async def async_step_user(
        self, user_input: dict[str, Any] | None = None
    ) -> config_entries.ConfigFlowResult:
        errors: dict[str, str] = {}

        if user_input is not None:
            host = user_input[CONF_HOST]
            port = user_input[CONF_PORT]
            await self.async_set_unique_id(f"{host}:{port}")
            self._abort_if_unique_id_configured()

            headers = (
                {"X-Genie-Token": user_input[CONF_TOKEN]}
                if user_input.get(CONF_TOKEN)
                else {}
            )
            try:
                session = async_get_clientsession(self.hass)
                async with asyncio.timeout(10):
                    async with session.get(
                        f"http://{host}:{port}/health", headers=headers
                    ) as resp:
                        resp.raise_for_status()
                        data = await resp.json(content_type=None)
                if not data.get("ok"):
                    raise ValueError("bridge returned ok=false")
            except Exception:  # noqa: BLE001 - config flow validation
                errors["base"] = "cannot_connect"
            else:
                return self.async_create_entry(
                    title=f"天猫精灵桥接 ({host}:{port})", data=user_input
                )

        schema = vol.Schema(
            {
                vol.Required(CONF_HOST, default=DEFAULT_HOST): str,
                vol.Required(CONF_PORT, default=DEFAULT_PORT): vol.All(
                    vol.Coerce(int), vol.Range(min=1, max=65535)
                ),
                vol.Optional(CONF_TOKEN, default=DEFAULT_TOKEN): str,
                vol.Optional(
                    CONF_SCAN_INTERVAL, default=DEFAULT_SCAN_INTERVAL
                ): vol.All(vol.Coerce(int), vol.Range(min=1, max=300)),
            }
        )
        return self.async_show_form(
            step_id="user", data_schema=schema, errors=errors
        )
