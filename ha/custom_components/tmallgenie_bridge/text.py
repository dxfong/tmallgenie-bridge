"""Text entity: type a voice command here, it is sent to the bridge."""

from __future__ import annotations

import logging

from homeassistant.components.text import TextEntity, TextMode
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity import DeviceInfo
from homeassistant.helpers.entity_platform import AddEntitiesCallback
from homeassistant.util import dt as dt_util

from .const import DOMAIN
from .coordinator import GenieBridgeApi, GenieBridgeCoordinator

_LOGGER = logging.getLogger(__name__)


async def async_setup_entry(
    hass: HomeAssistant,
    entry: ConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    data = hass.data[DOMAIN][entry.entry_id]
    async_add_entities(
        [GenieCommandText(data["api"], data["coordinator"], entry)]
    )


class GenieCommandText(TextEntity):
    """Input box for a natural-language command (e.g. 打开电热毯)."""

    _attr_has_entity_name = True
    _attr_name = "语音口令"
    _attr_icon = "mdi:microphone-message"
    _attr_mode = TextMode.TEXT
    _attr_native_min = 0
    _attr_native_max = 200
    _attr_native_value = ""
    _attr_should_poll = False

    def __init__(
        self,
        api: GenieBridgeApi,
        coordinator: GenieBridgeCoordinator,
        entry: ConfigEntry,
    ) -> None:
        self._api = api
        self._coordinator = coordinator
        self._attr_unique_id = f"{entry.entry_id}_command"
        # Stable entity_id: automation calls text.set_value on text.genie_command.
        self.entity_id = "text.genie_command"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, entry.entry_id)},
            name="天猫精灵桥接",
            manufacturer="tmallgenie_open",
            model="文本口令桥接",
        )

    async def async_set_value(self, value: str) -> None:
        """Called when the user types in the box or text.set_value is used.

        The entity is a *command input*, not a stored setting. HA's frontend
        (hui-text-entity-row) only calls text.set_value when the entered value
        differs from stateObj.state, and binds the input .value to that state.
        Keeping the last command as the state therefore makes it impossible to
        send the exact same text twice from the UI.

        Fix: keep state empty AND change extra_state_attributes on every send.
        The attribute change forces a state_changed event, so the frontend
        re-renders and resets the input box to empty. Without it, HA would
        suppress the update (same state + same attributes) and the typed text
        would stay in the DOM input, still blocking the next identical entry.
        The sent command remains visible as the `last_command` attribute here
        and on sensor.genie_reply.
        """
        value = (value or "").strip()
        if not value:
            return
        await self._api.async_say(value)
        self._attr_native_value = ""
        self._attr_extra_state_attributes = {
            "last_command": value,
            "sent_at": dt_util.utcnow().isoformat(),
        }
        self.async_write_ha_state()
        # Fetch the cloud reply as soon as possible.
        await self._coordinator.async_request_refresh()
