"""Exception classes (defined in the C extension; re-exported here)."""

from ._ubus import (  # noqa: F401
    UbusConnectionError,
    UbusError,
    UbusInvalidArgumentError,
    UbusMethodNotFoundError,
    UbusNotFoundError,
    UbusPermissionError,
    UbusTimeoutError,
)

# 1.x names
UbusMethodError = UbusMethodNotFoundError
UbusAuthError = UbusPermissionError
