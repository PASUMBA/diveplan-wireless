# DivePlan Wireless

A separate wireless edition of the DivePlan eight-thruster AUV mission editor, 3D preview, and permanent ESP32 controller firmware. The original DivePlan site remains unchanged.

## Use the mission editor

1. Flash the updated firmware bundle to the ESP32 over USB. Older firmware rejects the new movement names.
2. Connect your phone or laptop to the ESP32 hotspot named `DivePlan-AUV`.
3. Open `http://192.168.4.1/` and create the movement sequence.
4. Choose **Straight forward** to hold the compass heading captured when the run starts, or use **Half turn left/right** for a tracked 180° turn. Point the vehicle at its reference heading before Start/arming. Travel distance is time-based, so edit the straight-step durations. The **Out and back** preset combines these movements.
5. Choose the mode, preview the plan, then tap **Send mission to ESP32**.
6. Tap **Start** while the ESP32 is still reachable. The stored mission runs onboard after Wi-Fi disconnects. **Stop** works only while in Wi-Fi range.

Download the [one-time ESP32 firmware bundle](./DivePlan_Controller.zip). Connect the controller to Pixhawk TELEM2 at GPIO16/GPIO17, ground, 57600 baud. See the firmware README in the bundle for the complete setup.

The GitHub Pages copy is for planning. Direct mission upload uses the editor served by the ESP32 at `http://192.168.4.1/`, which works without mobile internet.

After changing the web editor, run `python3 tools/build_firmware.py` to regenerate `web_assets.h` and `DivePlan_Controller.zip`.
