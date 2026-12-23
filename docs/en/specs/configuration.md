# Node Configuration

## Payload format

```javascript
{
    // node ID / thing name
    "node_id": <node ID / thing name>,
    // node configuration
    "config": {
        // Data model type; always "default"
        "data_model": "default",

        // information
        "info": {
            "name": <node name>,
            "fw_version": <firmware version>,
            "type": <node type>,
            "model": <project name>
        },

        // list of node-level attributes (if any); same format as device attributes
        "attributes": [
            {
                "name": <attribute name>,
                "value": <attribute value>
            },
            // ... one entry per node-level attribute
        ],

        // list of devices
        "devices": [
            {
                "id": <device id>,                  // e.g., "Lightbulb"
                "type": <device type>,              // e.g., "esp.device.lightbulb"

                // list of attributes for this device (if any)
                "attributes": [
                    {
                        "name": <attribute name>,        // e.g., "mac"
                        "value": <attribute value>       // e.g., "xx:yy:zz:aa:bb:cc"
                    },
                    // ... one entry per attribute for this device
                ],

                "primary": <primary parameter id>,  // e.g., "Power"

                // list of parameters for this device
                "params": [
                    {
                        "id": <parameter id>,               // e.g., "Power"
                        "code": <parameter code>,           // e.g., "p" (short code for "<device>.<param>", unique in the node)
                        "type": <parameter type>,           // e.g., "esp.param.power"
                        "data_type": <parameter data type>, // e.g., "bool"

                        // list of properties: zero or more of:
                        // read, write, time_series, indexed, persist
                        "properties": [
                            "read",
                            "write",
                            // ... any other properties
                        ],

                        // canonical unit the value is reported in (if any)
                        "unit": <unit token>,               // e.g., "celsius"

                        // bounds (if any)
                        "bounds": {
                            "min": <min value>,
                            "max": <max value>,
                            "step": <minimal step>
                        },

                        "ui_type": <parameter UI type>,     // e.g., "esp.ui.toggle"

                        // labels for specific values (if any)
                        "valid_values": [
                            {
                                "value": <parameter value>, // e.g., 2
                                "label": <display text>     // e.g., "Jammed"
                            },
                            // ... one entry per enumerated value
                        ]
                    },
                    // ... one entry per parameter for this device
                ]
            },
            // ... one entry per device on the node
        ],

        // list of services
        "services": [
            // ... same format as "devices"
        ]
    }
}
```

## Notes

- Keys are emitted in the order shown. `info` and the node-level `attributes` array precede `devices` and `services`.
- `devices` and `services` share one internal list; a device with the "service" flag is emitted under `services`, everything else under `devices`. Both arrays are always present once the node has at least one device or service.
- Optional keys are omitted rather than emitted as `null`: `type`, `attributes`, `primary`, `params`, `code`, `unit`, `bounds`, `ui_type` and `valid_values` only appear when set.
- `data_type` is one of `"bool"`, `"int"`, `"int64"`, `"float"`, `"string"`, `"object"`, `"array"` (or `"invalid"` for an unset value).
- `unit` is the canonical unit of the parameter's values, as a machine token such as `celsius` or `lux` -- never a display symbol like `°C`. The client owns the symbol and its localisation. The standard tokens are the `ESP_RMAKER_UNIT_*` macros in `esp_rmaker_standard_types.h`, but the token set is open. A device declares the unit that it reports in, and does not convert to a house unit. A consumer that does not recognise a token should still show it: a hidden unit implies that the value is in the conventional unit.
- The standard param helpers set `unit` by default (`esp_rmaker_standard_params.c`): `percent` for brightness, dim, saturation and intensity; `degrees` for hue; `kelvin` for cct; `celsius` for temperature. A consumer sees these keys on nodes whose application code never called `esp_rmaker_param_add_unit()`.
- `valid_values` labels specific values of the parameter, as `{"value", "label"}` pairs. Each `value` has the parameter's `data_type`. Any scalar parameter can carry the list, `float` included; `object` and `array` parameters never carry it. The list is declarative: the node does not check written values against it, so a reported value can be outside the list. `bounds` describes only a numeric domain, so a parameter can carry both -- a 0-5 speed can be sliderable and still name its levels.
- `valid_strs` is not a Neo firmware field. Configs written by other tooling -- for example a Matter-derived config produced by the phone SDK -- may carry it as the degenerate form of `valid_values`, with every value equal to its label.
- `properties` reflects the parameter's property flags. `time_series` is emitted for both plain and cumulative timeseries parameters (see [Timeseries Data Collection](data_collection.md)); `persist` marks parameters whose values are written back to NVS.
- `info.model` is the build's project name and `info.fw_version` the build's firmware version when the node is created with the platform defaults. `info.name`, `info.type`, `info.fw_version` and `info.model` are also mirrored into the node's `device` tags and are reserved tag names (see [Node Tags](state_management.md#shadows)).
- The whole document is hashed (SHA-256) to detect changes. The node publishes [setNodeConfig](networking/cloud_communication.md#setnodeconfig) only when the hash differs from the value persisted in NVS, and that same hash is what is reported as `ncfg_ver` in the named shadow.
