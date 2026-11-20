# Bridge

Only present when `CONFIG_ESP_RMAKER_NEO_BRIDGE_ENABLE` is set (default off).

A bridge node connects devices of a different network (for example BLE mesh, Zigbee or Matter) to the cloud. Each bridged device is a **child**. A child is a cloud Thing with no MQTT connection of its own: the bridge sends and receives all child traffic on its own connection.

This page shows how an app uses the bridge API. The function details are in `esp_rmaker_bridge.h`. The wire format is in [Bridge Topics](networking/mqtt_topics.md#bridge-topics) and [Bridge events](networking/cloud_communication.md#bridge-events).

## Rules for the app

- **Create each child at each boot.** The SDK does not save the list of children. Create a child for each device that the bridge network knows, also after a reboot.
- **Use a stable local ID.** The local ID (for example a Zigbee EUI-64 or a BLE mesh UUID) identifies the child in NVS and in the cloud. The same device must get the same local ID on each boot. The SDK derives the thing name from it; see [Child thing name](#child-thing-name).
- **Build the devices at once.** The child and its node exist when `esp_rmaker_bridge_child_create()` returns. Do not wait for the cloud.
- **Do not retry.** The SDK registers the child in the cloud and retries by itself.
- **Remove a child only when the device leaves for good.** For a device that is out of range, call `esp_rmaker_bridge_child_mark_online(child, false)`.

## Child thing name

The SDK makes the thing name of a child from its local ID. The app does not choose it.

```text
<bridge thing name>--<first 7 bytes of SHA-256(local ID), as 14 lowercase hex characters>
```

For example, the local ID `0x00124b0001a2b3c4` gives the suffix `47bf53a34d5e71`. On a bridge with the thing name `1b4e28ba-2fa1-4d3b-a3f5-ce6f8a9b0c2d`, the child thing name is `1b4e28ba-2fa1-4d3b-a3f5-ce6f8a9b0c2d--47bf53a34d5e71`.

- **One local ID has one thing name.** The name is the same on each boot, and two local IDs get two different names. So a `removeChild` from one child can never remove the Thing of another child.
- **The hash is also the NVS key of the child.** Its values, schedules and triggers are stored under the same 14 characters.
- **Put a readable name in the device name parameter.** The user sees that name. The thing name is only an identifier.
- **A collision is very unlikely.** For 1000 children on one bridge, the chance that two local IDs give the same hash is about 1 in 140 billion. If it occurs, the second child gets `child_suffix_in_use` and stops; the first child does not change.

## Where the calls go

```mermaid
sequenceDiagram
    participant net as Bridge network
    participant app as App
    participant sdk as SDK
    participant cloud as Cloud

    app ->> sdk: esp_rmaker_node_init()
    loop Each device that the bridge network knows
        app ->> sdk: esp_rmaker_bridge_child_create(local_id)
        sdk -->> app: Child handle (Unregistered)
        app ->> sdk: Add devices to esp_rmaker_bridge_child_node()
        app ->> sdk: esp_rmaker_bridge_child_commit_devices()
    end
    Note over app,sdk: The devices work on the node now, with no cloud
    app ->> sdk: esp_rmaker_start()
    sdk ->> cloud: Connect and subscribe
    sdk ->> cloud: getGroupInfo (bridge)
    cloud -->> sdk: The primary group of the bridge
    loop Each Unregistered child, at most 8 requests at a time
        sdk ->> cloud: addChild
        cloud -->> sdk: bridgeAck (success)
        sdk -->> app: RMAKER_EVENT_BRIDGE_CHILD_ADDED
        sdk ->> cloud: Node config, online, child cloud information
        sdk ->> cloud: Full state report of the child
    end
    loop Each bridge network event
        alt A new device joins
            net -->> app: Device joined
            app ->> sdk: esp_rmaker_bridge_child_create(), add devices, commit
            Note over sdk,cloud: The SDK registers the child, as at boot
        else A device is reachable or not
            net -->> app: Device reachable or unreachable
            app ->> sdk: esp_rmaker_bridge_child_mark_online()
            sdk ->> cloud: online
        else A device value changes
            net -->> app: New value
            app ->> sdk: Update the parameter, as for the bridge node
            sdk ->> cloud: State report
        else A device leaves for good
            net -->> app: Device left
            app ->> sdk: esp_rmaker_bridge_remove_child_by_local_id()
            Note over sdk,cloud: See Removing a child
        end
    end
```

All of these calls work before the cloud registers the child. Before the registration, the SDK keeps the cloud traffic of the child and sends it at the registration. You can also create a child after `esp_rmaker_start()`, for example when the bridge network reports its devices late.

## Child states

Each child has a cloud state: `Unregistered`, `Registering` or `Registered`. The child exists on the node in all states. Only a remove ends the child.

```mermaid
sequenceDiagram
    participant app as App
    participant sdk as SDK
    participant cloud as Cloud

    app ->> sdk: esp_rmaker_bridge_child_create()
    Note over sdk: Unregistered
    sdk ->> cloud: addChild
    Note over sdk: Registering
    alt Success
        cloud -->> sdk: bridgeAck (success)
        Note over sdk: Registered
        sdk -->> app: RMAKER_EVENT_BRIDGE_CHILD_ADDED
    else Error or timeout
        cloud -->> sdk: bridgeAck (error), or no ack in 60 seconds
        Note over sdk: Unregistered
        sdk -->> app: RMAKER_EVENT_BRIDGE_CHILD_ADD_FAILED
        Note over sdk,cloud: The SDK sends addChild again, by the error
    end
```

A reboot frees all children. The app creates them again, and each one starts in `Unregistered`. `addChild` for a child that the cloud knows is not an error: the cloud answers with success.

What works in each state:

| | Unregistered or Registering | Registered |
| --- | --- | --- |
| Child node and devices | Yes | Yes |
| Parameter writes on the node, device callbacks | Yes | Yes |
| Parameter values in NVS | Yes | Yes |
| Schedules stored on the node | Yes | Yes |
| Automation triggers stored on the node | Yes, after `esp_rmaker_bridge_child_commit_devices()` | Yes |
| Node config to the cloud | The SDK keeps it for the registration | Yes |
| State report and `online` to the cloud | The SDK keeps it for the registration | Yes |
| Timeseries data | The SDK keeps it for the registration | Yes |
| Notifications | Fail with `ESP_RMAKER_INVALID_STATE` | Yes |
| Parameter writes, schedules and triggers from the cloud | No | Yes |

## Bridge with no user

The cloud rejects `addChild` from a bridge that is not in a home. So the SDK waits until the bridge has a group. The children work on the node during the wait.

```mermaid
sequenceDiagram
    participant app as App
    participant sdk as SDK
    participant cloud as Cloud
    participant user as User

    app ->> sdk: Create the children and build their devices
    sdk ->> cloud: getGroupInfo (bridge)
    cloud -->> sdk: No primary group
    Note over sdk: No addChild. The children work on the node.
    user ->> cloud: Add the bridge to a home
    cloud ->> sdk: getGroupInfo with the primary group
    loop Each UNREGISTERED child
        sdk ->> cloud: addChild
        cloud -->> sdk: bridgeAck (success)
        sdk -->> app: RMAKER_EVENT_BRIDGE_CHILD_ADDED
    end
```

## Removing a child

```mermaid
sequenceDiagram
    participant app as App
    participant sdk as SDK
    participant cloud as Cloud

    app ->> sdk: esp_rmaker_bridge_remove_child_by_local_id()
    alt Unregistered
        Note over sdk: Free the child on the node
        sdk -->> app: RMAKER_EVENT_BRIDGE_CHILD_REMOVED (empty thing name)
        Note over sdk,cloud: An earlier boot may have registered the child
        sdk ->> cloud: removeChild, when the subscription is live
    else Registering
        Note over sdk: Wait for the bridgeAck of addChild
        alt Success
            cloud -->> sdk: bridgeAck (success)
            sdk ->> cloud: removeChild
            Note over sdk: Free the child on the node
            sdk -->> app: RMAKER_EVENT_BRIDGE_CHILD_REMOVED
        else Error or timeout
            cloud -->> sdk: bridgeAck (error), or no ack in 60 seconds
            Note over sdk: Free the child on the node
            sdk -->> app: RMAKER_EVENT_BRIDGE_CHILD_REMOVED (empty thing name)
            sdk ->> cloud: removeChild, when the subscription is live
        end
    else Registered
        sdk ->> cloud: removeChild
        Note over sdk: Free the child on the node
        sdk -->> app: RMAKER_EVENT_BRIDGE_CHILD_REMOVED
        opt The cloud rejects the remove
            cloud -->> sdk: bridgeAck (error)
            sdk -->> app: RMAKER_EVENT_BRIDGE_CHILD_REMOVE_FAILED
        end
    end
```

After `RMAKER_EVENT_BRIDGE_CHILD_REMOVED`, the child handle is not valid. A remove also erases the parameter values, schedules and triggers of the child from NVS. While a remove waits, a create with the same local ID returns `ESP_RMAKER_INVALID_STATE`; create the child again after `REMOVED`.

The SDK keeps the cloud state only in RAM. So after a reboot, a child is `Unregistered` until its `addChild` gets an ack, even if the cloud registered it on an earlier boot. That is why a remove of an `Unregistered` child also sends `removeChild`. The cloud answers success for a child that it does not have.

- `removeChild` needs only the cloud subscription, not a group. The SDK sends it when the subscription is live.
- If it fails, the SDK sends it again on the next reconnect, or after `CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_RETRY_MAX_S`.
- If the app creates the child again before the SDK sends `removeChild`, the SDK drops the request. While the request waits for its ack, a create with the same local ID returns `ESP_RMAKER_INVALID_STATE`.

**Known gap:** the SDK keeps this request in RAM only. If the bridge reboots before the subscription is live, the request is lost, and the cloud keeps the child. When the user removes the bridge from its home, the cloud deletes all its children.

## Events

| Event | Meaning | What the app does |
| --- | --- | --- |
| `RMAKER_EVENT_BRIDGE_CHILD_ADDED` | The cloud registered the child. Posted once per boot for each child. | Nothing is necessary. |
| `RMAKER_EVENT_BRIDGE_CHILD_ADD_FAILED` | One registration attempt failed. The child stays, and the SDK retries. | Nothing is necessary. Do not free the child. To give up on it, remove it. |
| `RMAKER_EVENT_BRIDGE_CHILD_REMOVED` | The child is gone from the node. | Drop all references to the handle. |
| `RMAKER_EVENT_BRIDGE_CHILD_REMOVE_FAILED` | The cloud rejected a `removeChild`. The child is already gone from the node. | Log it. |
| `RMAKER_EVENT_BRIDGE_CHILD_GROUP_INFO_UPDATED` | The cloud changed the group of the child. | Nothing is necessary. |

## Registration details

### When the SDK sends addChild

The SDK sends `addChild` for an `Unregistered` child when both conditions are true:

- The cloud subscription is live, because the `bridgeAck` arrives on `from_cloud`.
- The last `getGroupInfo` reply of the bridge on this connection has a primary group.

| Option | Default | Effect |
| --- | --- | --- |
| `CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_MAX_IN_FLIGHT` | 8 | The maximum number of `addChild` requests that wait for a `bridgeAck`. |
| `CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_RETRY_MIN_S` | 5 | The delay before the first retry of a failed child. |
| `CONFIG_ESP_RMAKER_NEO_BRIDGE_REGISTER_RETRY_MAX_S` | 600 | The maximum retry delay. The delay doubles after each failure, up to this value. |

An `addChild` that gets no `bridgeAck` in 60 seconds fails with the error `timeout`. A new `getGroupInfo` reply of the bridge (for example after a reconnect) ends all retry delays, so a short connection loss does not hold the registration for minutes.

### Registration errors

`RMAKER_EVENT_BRIDGE_CHILD_ADD_FAILED` carries the error string. The SDK sorts the error into one of three actions:

- **Wait**: the SDK sends again when the bridge gets a `getGroupInfo` reply with a primary group.
- **Backoff**: the SDK sends again after the retry delay.
- **Stop**: the SDK sends again only when the app creates the child again with the same local ID.

| Error | Cause | Action |
| --- | --- | --- |
| `bridge_not_associated` | The bridge has no group. | Wait |
| `internal_error` | A cloud database read failed. | Backoff |
| `thing_create_failed` | The cloud could not create the Thing. | Backoff |
| `db_write_failed` | The cloud could not store the child. The cloud removed what it created. | Backoff |
| `group_assoc_failed` | The cloud could not add the child to the group. The cloud removed what it created. | Backoff |
| `timeout` | No `bridgeAck` in 60 seconds. | Backoff |
| `publish failed` | The bridge could not publish `addChild`. | Backoff |
| `child_suffix_in_use` | Another local ID has this thing name in the cloud. Two local IDs give the same hash, which is very unlikely. | Stop |
| `invalid_suffix` | The suffix does not match `^[a-zA-Z0-9_]{1,32}$`. The SDK always sends 14 hex characters, so this error means that the rules do not agree. | Stop |
| `missing_child_local_id` | The local ID is empty. The SDK rejects an empty local ID, so this error means an SDK bug. | Stop |
| `child_node_id mismatch` | The thing name in the `bridgeAck` is not the thing name of the child. The cloud keeps the thing name of a known local ID, so a child that an older SDK registered with another suffix gets this error. Remove the bridge from its home to delete its children, then add it again. | Stop |
| Any other string | A new cloud error. | Backoff |
