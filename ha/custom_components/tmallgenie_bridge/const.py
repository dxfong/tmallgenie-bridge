"""Constants for the TmallGenie Bridge integration."""

DOMAIN = "tmallgenie_bridge"

DEFAULT_HOST = "127.0.0.1"
DEFAULT_PORT = 8080
DEFAULT_SCAN_INTERVAL = 5
DEFAULT_TOKEN = ""

CONF_TOKEN = "token"
CONF_SCAN_INTERVAL = "scan_interval"

ATTR_TEXT = "text"
ATTR_LAST_COMMAND = "last_command"
ATTR_REPLY = "last_reply"
ATTR_FULL_REPLY = "full_reply"
ATTR_REPLY_SEQ = "reply_seq"
ATTR_REPLIES = "replies"

SERVICE_SAY = "say"
EVENT_REPLY = "tmallgenie_bridge_reply"
EVENT_COMMAND_SENT = "tmallgenie_bridge_command_sent"

# HA sensor state is limited to 255 characters.
SENSOR_STATE_MAX = 255
