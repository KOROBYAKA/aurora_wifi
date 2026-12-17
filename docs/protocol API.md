
# Protocol API

## Server (`protocol/server.h`)

### Public functions

| Function | Description |
|---|---|
| `server_default_config()` | Returns the default server configuration. |
| `server_init()` | Initializes the server instance and registers callbacks. |
| `server_handle_event()` | Passes an external event to the server FSM. |
| `server_get_state()` | Returns the current server state. |
| `server_get_stations()` | Provides access to registered stations. |

### Callbacks (`server_ops_t`)

| Callback | Description |
|---|---|
| `send_unicast` | Sends a UDP datagram to a station. |
| `send_broadcast` | Broadcasts a UDP datagram. |
| `monotonic_now_ns` | Returns monotonic time. |
| `realtime_now_ns` | Returns realtime clock time. |
| `timer_arm` | Arms a timer. |
| `timer_cancel` | Cancels a timer. |
| `submit_measurement` | Delivers measurement data to the controller. |
| `experiment_finished` | Reports experiment completion. |

## Client (`protocol/client.h`)

### Public functions

| Function | Description |
|---|---|
| `client_init()` | Initializes the client instance and registers callbacks. |
| `client_handle_event()` | Passes an external event to the client FSM. |

### Callback responsibilities (`client_ops_t`)

- UDP transmission.
- Clock access.
- Timer management.
- PTP synchronization.
- Packet generator configuration and control.
- Service reset.

### External events

- Network initialization.
- UDP message reception.
- PTP synchronization completion.
- Timer expiration.
- Packet generator completion.

## Codec (`protocol/protocol.h`)

| Function | Description |
|---|---|
| `protocol_encode()` | Serializes a protocol message into a byte buffer. |
| `protocol_decode()` | Deserializes and validates a received datagram. |
| `protocol_start_test_valid()` | Validates test configuration fields. |

## Integration

Both protocol instances are event-driven FSMs.
Platform-specific operations are provided through callbacks.
The application owns the sockets, timers, tasks and synchronization services.
The `context` pointer provides callbacks with access to application-specific data.
