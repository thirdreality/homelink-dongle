/* HomeLink-616 upstream sync (14aa2e13, #333): the Markdown that the device.guide command returns.
 * Upstream embeds main/guide.md (assembled by cmake/device_guide.cmake, NUL-terminated, at most 4096 bytes) as
 * muse_device_guide_md. That text describes an ESP32 board with optional display/sensors, so Home Link carries its
 * own short text instead (upstream's guide.md is kept verbatim in muse/guide.md for reference).
 * SYNC-TODO: PLACEHOLDER wording - needs a product review before release. Not exercised on a board. */
const char muse_device_guide_md[] =
    "# HomeLink616\n"
    "\n"
    "A small Wi-Fi dongle (BL616CL) connected to Muse over Wi-Fi. It has no screen, camera, microphone or\n"
    "sensors. Muse uses it through the commands it lists.\n"
    "\n"
    "## What it can do\n"
    "\n"
    "- If it lists `device.discover`, it's a bridge to the home network. The scan runs from the dongle and takes\n"
    "  up to about 90 seconds: work from the last result rather than starting another. Muse can reach the devices\n"
    "  it finds through the dongle's network tunnel.\n"
    "- `device.health` reports its connection state.\n"
    "\n"
    "## Setup and reset\n"
    "\n"
    "- It is set up from the Muse app over Bluetooth; a short press of its button confirms the pairing.\n"
    "- Holding the button for 5 seconds erases its setup, including the saved Wi-Fi.\n";
