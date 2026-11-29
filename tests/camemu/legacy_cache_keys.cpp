// Emit the filenames an older plugin derived for this exact emulator and SDK.
// Real cameras can return the same model string for both of these keys.
#include "config.h"

#include <glib.h>
#include <pylon/BaslerUniversalInstantCamera.h>
#include <pylon/PylonIncludes.h>

#include <iostream>

int main() {
  Pylon::PylonAutoInitTerm runtime;
  Pylon::CDeviceInfo info;
  info.SetSerialNumber("0815-0000");
  Pylon::CBaslerUniversalInstantCamera camera(
      Pylon::CTlFactory::GetInstance().CreateFirstDevice(info));
  camera.Open();
  for (const auto& model : {camera.DeviceModelName.GetValue(),
                            camera.GetDeviceInfo().GetModelName()}) {
    const auto key = camera.GetDeviceInfo().GetFullName() + "_" + model + "_" +
                     camera.DeviceFirmwareVersion.GetValue() + "_" +
                     Pylon::GetPylonVersionString() + "_" + VERSION;
    gchar* digest =
        g_compute_checksum_for_string(G_CHECKSUM_SHA256, key.c_str(), -1);
    std::cout << digest << '\n';
    g_free(digest);
  }
}
