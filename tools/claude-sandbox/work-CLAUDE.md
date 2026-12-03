# VdMot controller – remote diagnosis

This container reaches exactly one device in the local network: the VdMot
controller (ESP32 web interface at `http://$CONTROLLER_IP`). Use the `vdm`
helper, it adds the login:

```sh
vdm GET /api/state                      # everything: valves, sensors, zones, ESP32 heap
vdm GET /api/log                        # log of the ESP32 and the STM32
vdm GET /api/moves ch=4                 # last motor runs of valve 5 (ch is 0-based)
vdm POST /api/valvetest action=start ch=4
vdm POST /api/valvetest action=goto pos=20
vdm POST /api/valvetest action=step delta=50     # 0.1 %
vdm POST /api/valvetest action=end
vdm POST /api/capture ch=4              # record the next job of valve 5
vdm POST /api/calibrate ch=4            # calibrate valve 5
vdm GET /api/capture.csv > capture.csv  # the last recording
vdm POST /api/debug/stm32 msg=0x40      # raw link request (hex payload=...)
```

The protocol and the meaning of the fields are described in the
repository (github.com/apoapoapo/VdMot_Controller):
`docs/protocol/stm32-esp32-link.md`, `docs/design/esp32-control-and-integration.md`.

Rules:
- Valve tests, recordings, calibrations and reading are fine. End every
  valve test you start.
- Ask the owner first before changing the configuration, uploading
  firmware, resetting a controller or sending requests that store
  something on the STM32 (SET_SYSTEM_CONFIG, SET_MOTOR_PARAMS,
  SET_CHANNELS, RESET).
- The heating is in use: do not leave valves closed for long.
- The ESP32 has little free memory: no parallel requests, no tight
  polling loops (one request every few seconds is fine).
