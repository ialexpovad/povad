// BLE GATT peripheral on Windows 10 1803+ through WinRT's
// GattServiceProvider (C++/WinRT, linked with windowsapp). Event handlers run
// on WinRT thread-pool threads and only touch state under the mutex; close()
// stops advertising and revokes every handler before the provider is released.
//
// Windows advertises a GATT service under the computer's own Bluetooth name:
// the configured name cannot be set here, and limited advertising may omit
// data that scanners use to filter by the service UUID.
#include "transport_ble_windows.hpp"

#if defined(_MSC_VER) && !defined(_CPPUNWIND)
#error The Windows native asset requires C++ exception unwinding (/EHsc).
#endif

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace gatt = winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
namespace streams = winrt::Windows::Storage::Streams;

namespace {

std::atomic<bool> adapter_reserved{false};

class BleStartupTrace {
 public:
  BleStartupTrace() {
    wchar_t* path = nullptr;
    if (_wdupenv_s(&path, nullptr, L"POVAD_BLE_STARTUP_TRACE") == 0 &&
        path != nullptr && *path != L'\0') {
      std::FILE* file = nullptr;
      if (_wfopen_s(&file, path, L"wb") == 0) file_.reset(file);
    }
    std::free(path);
    record("BLE bridge worker created");
  }

  void record(const char* message) const {
    if (!file_) return;
    std::fputs(message, file_.get());
    std::fputc('\n', file_.get());
    std::fflush(file_.get());
  }

  void advertising_ready(const povad::WinrtAdvertising& advertising) const {
    if (!file_) return;
    const auto message = advertising.diagnostic("BLE advertising confirmed");
    record(message.c_str());
  }

 private:
  std::unique_ptr<std::FILE, decltype(&std::fclose)> file_{nullptr, &std::fclose};
};

uint64_t now_ms() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}

winrt::guid parse_uuid(const char* value) {
  std::string uuid(value);
  if (uuid.size() == 4) uuid = "0000" + uuid + "-0000-1000-8000-00805f9b34fb";
  return winrt::guid(uuid);
}

std::string hresult_diagnostic(const char* operation, const winrt::hresult_error& error) {
  char code[11];
  std::snprintf(code, sizeof(code), "0x%08X", static_cast<unsigned int>(error.code().value));
  return std::string(operation) + " (HRESULT=" + code + ")";
}

void check_bluetooth_result(const char* operation, povad::WinrtBluetoothError error) {
  using Error = povad::WinrtBluetoothError;
  if (error == Error::Success) return;
  const auto message = std::string(operation) + " (BluetoothError=" +
      std::to_string(static_cast<int>(error)) + ")";
  const auto code = error == Error::NotSupported || error == Error::TransportNotSupported ?
      PV_UNSUPPORTED_PLATFORM : PV_NATIVE_FAILURE;
  throw povad::TransportError(code, message.c_str());
}

} // namespace

namespace povad {

struct BleServer::Impl {
  BleStartupTrace trace;
  gatt::GattServiceProvider provider{nullptr};
  gatt::GattLocalCharacteristic write_characteristic{nullptr};
  gatt::GattLocalCharacteristic notify_characteristic{nullptr};
  winrt::event_token write_token{};
  winrt::event_token subscribers_token{};
  winrt::event_token advertising_token{};
  bool write_handler_registered = false;
  bool subscribers_handler_registered = false;
  bool advertising_handler_registered = false;
  bool reserved = false;
  bool apartment_initialized = false;

  std::mutex mutex;
  std::condition_variable advertising_changed;
  WinrtAdvertising advertising;
  bool advertising_started = false;
  bool shutting_down = false;
  gatt::GattSubscribedClient owner{nullptr};
  std::wstring owner_id;   // The client's device ID (writes or subscription).
  bool disconnected = false;
  int event = 0;
  std::string fault;
  std::deque<std::vector<uint8_t>> incoming;
  std::deque<uint64_t> received_at;
  size_t incoming_offset = 0, incoming_size = 0;
  size_t limit = 65536;
  uint32_t max_age_ms = 2000;

  void on_advertisement(gatt::GattServiceProvider const& sender,
      gatt::GattServiceProviderAdvertisementStatusChangedEventArgs const& args) {
    std::lock_guard<std::mutex> lock(mutex);
    if (shutting_down || provider == nullptr || sender != provider) return;
    try {
      const auto update = require_ble_object(args, "advertising event arguments");
      advertising = {update.Status(), update.Error()};
      if (fault.empty() && advertising.failed(advertising_started)) {
        fault = advertising.diagnostic(
            advertising_started ? "BLE advertising stopped" : "BLE advertising failed to start");
      }
    } catch (const winrt::hresult_error& error) {
      if (fault.empty()) fault = hresult_diagnostic("Cannot read BLE advertising status", error);
    } catch (const TransportError& error) {
      if (fault.empty()) fault = error.what();
    } catch (...) {
      if (fault.empty()) fault = "Cannot read BLE advertising status";
    }
    advertising_changed.notify_all();
  }

  void claim(const std::wstring& device) {
    // Called with the mutex held: the first client owns the bridge.
    if (owner_id.empty()) {
      owner_id = device;
      disconnected = false;
      event = 1;
    }
  }

  void on_write(gatt::GattLocalCharacteristic const& characteristic,
      gatt::GattWriteRequestedEventArgs const& args) {
    auto deferral = args.GetDeferral();
    try {
      const auto request = args.GetRequestAsync().get();
      if (request == nullptr) {
        deferral.Complete();
        return;
      }
      const std::wstring device(args.Session().DeviceId().Id());
      const auto buffer = request.Value();
      std::vector<uint8_t> bytes(buffer.Length());
      streams::DataReader::FromBuffer(buffer).ReadBytes(bytes);
      bool refused = false;
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (shutting_down || characteristic != write_characteristic || !fault.empty() ||
            request.Offset() != 0) {
          refused = true;
        } else {
          claim(device);
        }
        if (!refused && (owner_id != device || disconnected)) {
          if (owner_id != device) event = 2;
          refused = true;
        } else if (!refused && bytes.size() > limit - incoming_size) {
          fault = "BLE input queue overflow; delivery is uncertain";
          refused = true;
        } else if (!refused && !bytes.empty()) {
          incoming_size += bytes.size();
          incoming.push_back(std::move(bytes));
          received_at.push_back(now_ms());
        }
      }
      if (request.Option() == gatt::GattWriteOption::WriteWithResponse) {
        if (refused) request.RespondWithProtocolError(gatt::GattProtocolError::WriteNotPermitted());
        else request.Respond();
      }
    } catch (...) {
      std::lock_guard<std::mutex> lock(mutex);
      if (!shutting_down && characteristic == write_characteristic && fault.empty())
        fault = "BLE write handling failed; delivery is uncertain";
    }
    deferral.Complete();
  }

  void on_subscribers(gatt::GattLocalCharacteristic const& characteristic,
      winrt::Windows::Foundation::IInspectable const&) {
    try {
      const auto clients = characteristic.SubscribedClients();
      std::lock_guard<std::mutex> lock(mutex);
      if (shutting_down || characteristic != notify_characteristic) return;
      if (owner != nullptr) {
        bool still = false;
        for (const auto& client : clients) {
          if (client == owner) still = true;
        }
        if (!still) {
          owner = nullptr;
          disconnected = true;
        }
        return;
      }
      for (const auto& client : clients) {
        const std::wstring device(client.Session().DeviceId().Id());
        claim(device);
        if (device == owner_id) {
          owner = client;
          return;
        }
        event = 2;
      }
    } catch (...) {
      std::lock_guard<std::mutex> lock(mutex);
      if (!shutting_down && characteristic == notify_characteristic && fault.empty())
        fault = "BLE subscription handling failed";
    }
  }

  bool stop() {
    bool advertising_aborted;
    {
      std::lock_guard<std::mutex> lock(mutex);
      shutting_down = true;
      advertising_aborted = advertising.status == WinrtAdvertisementStatus::Aborted;
    }
    try {
      if (provider != nullptr) {
        if (!advertising_aborted) {
          trace.record("Checking GATT advertising before cleanup");
          const WinrtAdvertising current{provider.AdvertisementStatus(), std::nullopt};
          if (current.active()) provider.StopAdvertising();
        }
        trace.record("Revoking GATT event handlers");
        if (write_handler_registered) {
          write_characteristic.WriteRequested(write_token);
          write_handler_registered = false;
        }
        if (subscribers_handler_registered) {
          notify_characteristic.SubscribedClientsChanged(subscribers_token);
          subscribers_handler_registered = false;
        }
        if (advertising_handler_registered) {
          provider.AdvertisementStatusChanged(advertising_token);
          advertising_handler_registered = false;
        }
        trace.record("Releasing GATT objects");
      }
    } catch (const winrt::hresult_error& error) {
      const auto message = hresult_diagnostic("Windows BLE cleanup could not be confirmed", error);
      trace.record(message.c_str());
      return false;
    } catch (...) {
      trace.record("Windows BLE cleanup could not be confirmed");
      return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    owner = nullptr;
    owner_id.clear();
    incoming.clear();
    received_at.clear();
    incoming_size = 0;
    incoming_offset = 0;
    write_handler_registered = false;
    subscribers_handler_registered = false;
    advertising_handler_registered = false;
    advertising_started = false;
    advertising = {};
    disconnected = false;
    event = 0;
    fault.clear();
    shutting_down = false;
    write_characteristic = nullptr;
    notify_characteristic = nullptr;
    provider = nullptr;
    return true;
  }
};

BleServer::BleServer() : impl_(new Impl) {}
BleServer::~BleServer() { close(); }

BleStartResult BleServer::listen(const pv_config& config) {
  auto& s = *impl_;
  s.trace.record("Serial port opened; starting Windows BLE");
  if (!close()) throw TransportError(PV_NATIVE_FAILURE, "Previous BLE shutdown is uncertain");
  bool available = false;
  if (!adapter_reserved.compare_exchange_strong(available, true))
    throw TransportError(PV_BUSY, "Bluetooth adapter already has a Povad BLE bridge");
  s.reserved = true;
  s.limit = config.queue_limit;
  s.max_age_ms = config.queue_age_ms;
  const bool paired = config.ble_require_pairing != 0;
  const char* operation = "Cannot initialize WinRT for BLE";
  try {
    s.trace.record("Initializing WinRT");
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    s.apartment_initialized = true;
    operation = "Cannot query Windows Bluetooth adapter";
    s.trace.record("Querying default Bluetooth adapter");
    const auto adapter = require_ble_object(
        winrt::Windows::Devices::Bluetooth::BluetoothAdapter::GetDefaultAsync(),
        "adapter query operation").get();
    if (adapter == nullptr || !adapter.IsPeripheralRoleSupported()) {
      throw TransportError(PV_UNSUPPORTED_PLATFORM,
          "This Bluetooth adapter does not support the BLE peripheral role");
    }
    operation = "Cannot publish BLE GATT service";
    s.trace.record("Creating GATT service");
    const auto create = require_ble_object(
        gatt::GattServiceProvider::CreateAsync(parse_uuid(config.ble_service_uuid)),
        "GATT service creation operation");
    const auto created = require_ble_object(create.get(), "GATT service creation result");
    check_bluetooth_result(operation, created.Error());
    {
      std::lock_guard<std::mutex> lock(s.mutex);
      s.provider = require_ble_object(created.ServiceProvider(), "GATT service provider");
    }
    const auto service = require_ble_object(s.provider.Service(), "local GATT service");

    operation = "Cannot publish BLE write characteristic";
    s.trace.record("Creating GATT write characteristic");
    gatt::GattLocalCharacteristicParameters write;
    write.CharacteristicProperties(paired ? gatt::GattCharacteristicProperties::Write :
        gatt::GattCharacteristicProperties::Write |
        gatt::GattCharacteristicProperties::WriteWithoutResponse);
    write.WriteProtectionLevel(paired ? gatt::GattProtectionLevel::EncryptionRequired :
        gatt::GattProtectionLevel::Plain);
    const auto create_write = require_ble_object(
        service.CreateCharacteristicAsync(parse_uuid(config.ble_write_uuid), write),
        "write characteristic creation operation");
    const auto write_result = require_ble_object(create_write.get(), "write characteristic creation result");
    check_bluetooth_result(operation, write_result.Error());
    operation = "Cannot publish BLE notify characteristic";
    s.trace.record("Creating GATT notify characteristic");
    gatt::GattLocalCharacteristicParameters notify;
    notify.CharacteristicProperties(gatt::GattCharacteristicProperties::Notify);
    notify.ReadProtectionLevel(paired ? gatt::GattProtectionLevel::EncryptionRequired :
        gatt::GattProtectionLevel::Plain);
    const auto create_notify = require_ble_object(
        service.CreateCharacteristicAsync(parse_uuid(config.ble_notify_uuid), notify),
        "notify characteristic creation operation");
    const auto notify_result = require_ble_object(create_notify.get(), "notify characteristic creation result");
    check_bluetooth_result(operation, notify_result.Error());
    {
      std::lock_guard<std::mutex> lock(s.mutex);
      s.write_characteristic = require_ble_object(write_result.Characteristic(), "write characteristic");
      s.notify_characteristic = require_ble_object(notify_result.Characteristic(), "notify characteristic");
    }
    operation = "Cannot register BLE event handlers";
    s.trace.record("Registering GATT event handlers");
    // A delegate that WinRT has already dispatched may outlive revocation.
    const std::weak_ptr<Impl> weak = impl_;
    s.write_token = s.write_characteristic.WriteRequested(
        [weak](auto const& sender, auto const& args) {
          if (auto self = weak.lock()) self->on_write(sender, args);
        });
    s.write_handler_registered = true;
    s.subscribers_token = s.notify_characteristic.SubscribedClientsChanged(
        [weak](auto const& sender, auto const& args) {
          if (auto self = weak.lock()) self->on_subscribers(sender, args);
        });
    s.subscribers_handler_registered = true;
    s.advertising_token = s.provider.AdvertisementStatusChanged(
        [weak](auto const& sender, auto const& args) {
          if (auto self = weak.lock()) self->on_advertisement(sender, args);
        });
    s.advertising_handler_registered = true;

    operation = "Cannot start BLE advertising";
    s.trace.record("Starting GATT advertising");
    gatt::GattServiceProviderAdvertisingParameters advertising;
    advertising.IsConnectable(true);
    advertising.IsDiscoverable(true);
    s.provider.StartAdvertising(advertising);
    operation = "Cannot read BLE advertising status";
    s.trace.record("Reading GATT advertising status");
    const auto status = s.provider.AdvertisementStatus();
    std::unique_lock<std::mutex> lock(s.mutex);
    // Prefer a delivered event to the property read, which has no error code.
    // If the property already says Aborted, give its event time to deliver the cause.
    if (!s.advertising.error) s.advertising.status = status;
    s.advertising_changed.wait_for(lock, std::chrono::seconds(5), [&s] {
      return !s.fault.empty() || s.advertising.active();
    });
    if (!s.fault.empty() || !s.advertising.active()) {
      auto message = s.fault.empty() ?
          s.advertising.diagnostic(s.advertising.failed() ?
              "BLE advertising failed to start" : "BLE advertising startup timed out") : s.fault;
      s.trace.record(message.c_str());
      return {PV_NATIVE_FAILURE, std::move(message)};
    }
    s.advertising_started = true;
    s.trace.advertising_ready(s.advertising);
    return {};
  } catch (const TransportError& error) {
    s.trace.record(error.what());
    throw;
  } catch (const winrt::hresult_error& error) {
    const auto message = hresult_diagnostic(operation, error);
    s.trace.record(message.c_str());
    throw TransportError(PV_NATIVE_FAILURE, message.c_str());
  } catch (...) {
    s.trace.record(operation);
    throw TransportError(PV_NATIVE_FAILURE, operation);
  }
}

BleAcceptResult BleServer::accept() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  auto& s = *impl_;
  if (!s.fault.empty()) throw TransportError(PV_NATIVE_FAILURE, s.fault.c_str());
  if (!s.incoming.empty() && now_ms() - s.received_at.front() > s.max_age_ms)
    throw TransportError(PV_NATIVE_FAILURE, "BLE input queue timed out; delivery is uncertain");
  const BleAcceptResult result{s.event, s.advertising.limited()};
  s.event = 0;
  return result;
}

bool BleServer::connected() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return !impl_->owner_id.empty();
}

bool BleServer::write_pending() const {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  return impl_->incoming_size != 0;
}

bool BleServer::close_client() {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  auto& s = *impl_;
  s.owner = nullptr;
  s.owner_id.clear();
  s.disconnected = false;
  s.incoming.clear();
  s.received_at.clear();
  s.incoming_size = 0;
  s.incoming_offset = 0;
  return true;
}

int64_t BleServer::receive(uint8_t* data, size_t capacity) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  auto& s = *impl_;
  if (!s.fault.empty()) throw TransportError(PV_DELIVERY_UNCERTAIN, s.fault.c_str());
  if (s.disconnected) return 0;
  if (s.incoming.empty()) return -1;
  const auto& front = s.incoming.front();
  const size_t count = std::min(capacity, front.size() - s.incoming_offset);
  std::memcpy(data, front.data() + s.incoming_offset, count);
  s.incoming_offset += count;
  s.incoming_size -= count;
  if (s.incoming_offset == front.size()) {
    s.incoming.pop_front();
    s.received_at.pop_front();
    s.incoming_offset = 0;
  }
  return static_cast<int64_t>(count);
}

size_t BleServer::send(const uint8_t* data, size_t length) {
  gatt::GattSubscribedClient client{nullptr};
  gatt::GattLocalCharacteristic characteristic{nullptr};
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto& s = *impl_;
    if (!s.fault.empty()) throw TransportError(PV_DELIVERY_UNCERTAIN, s.fault.c_str());
    if (s.owner == nullptr || s.disconnected) return 0;
    client = s.owner;
    characteristic = s.notify_characteristic;
  }
  try {
    // An attribute value is at most 512 bytes; a notification fits the PDU.
    const size_t count = std::min({length,
        static_cast<size_t>(std::max<uint16_t>(20, client.MaxNotificationSize())), size_t(512)});
    streams::DataWriter writer;
    writer.WriteBytes(winrt::array_view<const uint8_t>(data, data + count));
    const auto result = characteristic.NotifyValueAsync(writer.DetachBuffer(), client).get();
    if (result.Status() != gatt::GattCommunicationStatus::Success) return 0;
    return count;
  } catch (...) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->fault.empty()) impl_->fault = "BLE notification failed; delivery is uncertain";
    throw TransportError(PV_DELIVERY_UNCERTAIN, impl_->fault.c_str());
  }
}

bool BleServer::close() {
  auto& s = *impl_;
  if (!s.stop()) return false;
  if (s.apartment_initialized) {
    s.trace.record("Uninitializing WinRT");
    winrt::uninit_apartment();
    s.apartment_initialized = false;
  }
  if (s.reserved) {
    s.trace.record("Windows BLE cleanup finished");
    s.reserved = false;
    adapter_reserved = false;
  }
  return true;
}

} // namespace povad
