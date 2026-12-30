"""Sensor entity: latest cloud reply text."""

from __future__ import annotations

from homeassistant.components.sensor import SensorEntity
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity import DeviceInfo
from homeassistant.helpers.entity_platform import AddEntitiesCallback
from homeassistant.helpers.update_coordinator import CoordinatorEntity

from .const import (
    ATTR_FULL_REPLY,
    ATTR_LAST_COMMAND,
    ATTR_REPLY,
    ATTR_REPLY_SEQ,
    DOMAIN,
    SENSOR_STATE_MAX,
)
from .coordinator import GenieBridgeCoordinator


async def async_setup_entry(
    hass: HomeAssistant,
    entry: ConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    coordinator: GenieBridgeCoordinator = hass.data[DOMAIN][entry.entry_id][
        "coordinator"
    ]
    async_add_entities([GenieReplySensor(coordinator, entry)])


class GenieReplySensor(CoordinatorEntity, SensorEntity):
    """Latest reply text from the Alibaba cloud."""

    _attr_has_entity_name = True
    _attr_name = "最后回复"
    _attr_icon = "mdi:message-text-outline"
    _attr_should_poll = False

    def __init__(self, coordinator: GenieBridgeCoordinator, entry: ConfigEntry) -> None:
        super().__init__(coordinator)
        self._attr_unique_id = f"{entry.entry_id}_reply"
        # Stable entity_id so automations can hardcode sensor.genie_reply
        # regardless of the translated display name.
        self.entity_id = "sensor.genie_reply"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, entry.entry_id)},
            name="天猫精灵桥接",
            manufacturer="tmallgenie_open",
            model="文本口令桥接",
        )

    @property
    def native_value(self):
        reply = (self.coordinator.data or {}).get(ATTR_REPLY, "") or ""
        return reply[:SENSOR_STATE_MAX]

    @property
    def extra_state_attributes(self):
        data = self.coordinator.data or {}
        return {
            ATTR_FULL_REPLY: data.get(ATTR_REPLY, ""),
            ATTR_LAST_COMMAND: data.get(ATTR_LAST_COMMAND, ""),
            "command_age_sec": data.get("command_age_sec", -1),
            "reply_age_sec": data.get("reply_age_sec", -1),
            ATTR_REPLY_SEQ: data.get(ATTR_REPLY_SEQ, 0),
            "gateway_connected": data.get("gateway_connected", False),
            "account_authorized": data.get("account_authorized", False),
        }

    @property
    def available(self) -> bool:
        return bool(
            self.coordinator.last_update_success
            and (self.coordinator.data or {}).get("gateway_connected", False)
        )
