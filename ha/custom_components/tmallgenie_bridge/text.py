"""Text entity: type a voice command here, it is sent to the bridge."""

from __future__ import annotations

import logging

from homeassistant.components.text import TextEntity, TextMode
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant, callback
from homeassistant.helpers.entity import DeviceInfo
from homeassistant.helpers.entity_platform import AddEntitiesCallback
from homeassistant.helpers.event import async_call_later
from homeassistant.util import dt as dt_util

from .const import DOMAIN
from .coordinator import GenieBridgeApi, GenieBridgeCoordinator

_LOGGER = logging.getLogger(__name__)

# How long the sent command stays visible in the box (and in the logbook)
# before the input is reset for the next command.
CLEAR_DELAY = 0.8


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
        self._clear_unsub = None

    async def async_set_value(self, value: str) -> None:
        """Send the typed command, then make the box ready for the same text.

        HA frontend (hui-text-entity-row) binds the input `.value` to
        `stateObj.state` and only calls text.set_value when the entered value
        differs from that state. Lit updates a bound property ONLY when the
        bound value changes, so merely emitting a state_changed event with an
        unchanged state does not clear the DOM input: the typed text stays in
        the box and the next identical entry fires no change event.

        Therefore the state must really change on every send:

          1. set state to the command just sent  -> real state change, so the
             logbook shows the command and Lit commits a different .value;
          2. after CLEAR_DELAY, set state back to "" -> another real state
             change, so Lit writes "" into the DOM input and clears the box.

        The next identical command is then a genuine value change and works.
        `last_command` / `sent_at` attributes keep a record after the reset.
        """
        value = (value or "").strip()
        if not value:
            return
        await self._api.async_say(value)

        # Cancel a pending clear from a previous rapid send.
        if self._clear_unsub:
            self._clear_unsub()
            self._clear_unsub = None

        self._attr_native_value = value
        self._attr_extra_state_attributes = {
            "last_command": value,
            "sent_at": dt_util.utcnow().isoformat(),
        }
        self.async_write_ha_state()
        self._clear_unsub = async_call_later(
            self.hass, CLEAR_DELAY, self._clear_input
        )
        # Fetch the cloud reply as soon as possible.
        await self._coordinator.async_request_refresh()

    @callback  # run on the event loop, NOT in an executor thread
    def _clear_input(self, _now=None) -> None:
        """Reset the input box (state change -> frontend clears the DOM value).

        Without @callback, async_call_later treats a plain sync method as an
        executor job and async_write_ha_state() raises the HA thread-safety
        RuntimeError, so the clear never happens.
        """
        self._clear_unsub = None
        self._attr_native_value = ""
        self.async_write_ha_state()

    async def async_will_remove_from_hass(self) -> None:
        """Cancel the pending clear when the entity is removed."""
        if self._clear_unsub:
            self._clear_unsub()
            self._clear_unsub = None
