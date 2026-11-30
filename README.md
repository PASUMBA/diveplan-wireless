# DivePlan Wireless

A separate wireless edition of the DivePlan eight-thruster AUV mission editor, 3D preview, and permanent ESP32 controller firmware. The original DivePlan site remains unchanged.

## Use the mission editor

1. Flash the firmware bundle once to the ESP32 over USB.
2. Connect your phone or laptop to the ESP32 hotspot named `DivePlan-AUV`.
3. Open `http://192.168.4.1/` and create the movement sequence.
4. Choose the mode and movement durations, preview the plan, then tap **Send mission to ESP32**.
5. Tap **Start** while the ESP32 is still reachable. The stored mission runs onboard after Wi-Fi disconnects. **Stop** works only while in Wi-Fi range.

Download the [one-time ESP32 firmware bundle](./DivePlan_Controller.zip). Connect the controller to Pixhawk TELEM2 at GPIO16/GPIO17, ground, 57600 baud. See the firmware README in the bundle for the complete setup.

The GitHub Pages copy is for planning. Direct mission upload uses the editor served by the ESP32 at `http://192.168.4.1/`, which works without mobile internet.
