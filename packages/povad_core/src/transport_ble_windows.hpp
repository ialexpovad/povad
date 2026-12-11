#pragma once

#include "transport.hpp"

#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Devices.Bluetooth.h>

#include <optional>
#include <string>

namespace povad {

// Calling a projected method on a null WinRT object can dereference its ABI
// pointer before C++/WinRT can translate a failed HRESULT.
template <typename T>
T require_ble_object(T object, const char* name) {
  if (object == nullptr) {
    const auto message = std::string("Windows returned no BLE ") + name;
    throw TransportError(PV_NATIVE_FAILURE, message.c_str());
  }
  return object;
}

using WinrtAdvertisementStatus =
    winrt::Windows::Devices::Bluetooth::GenericAttributeProfile::GattServiceProviderAdvertisementStatus;
using WinrtBluetoothError = winrt::Windows::Devices::Bluetooth::BluetoothError;

struct WinrtAdvertising {
  WinrtAdvertisementStatus status = WinrtAdvertisementStatus::Created;
  // Only AdvertisementStatusChanged supplies an error code.
  std::optional<WinrtBluetoothError> error;

  bool limited() const { return status == WinrtAdvertisementStatus::StartedWithoutAllAdvertisementData; }
  bool active() const { return status == WinrtAdvertisementStatus::Started || limited(); }

  bool failed(bool advertising_started = false) const {
    return status == WinrtAdvertisementStatus::Aborted ||
        (!active() && (advertising_started || (error && *error != WinrtBluetoothError::Success)));
  }

  std::string diagnostic(const char* operation) const {
    return std::string(operation) + " (AdvertisementStatus=" +
        std::to_string(static_cast<int>(status)) + ", BluetoothError=" +
        (error ? std::to_string(static_cast<int>(*error)) : "unavailable") + ")";
  }
};

} // namespace povad
