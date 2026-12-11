#include "transport.hpp"

namespace povad {
struct BleServer::Impl {};
BleServer::BleServer() : impl_(new Impl) {}
BleServer::~BleServer() = default;
BleStartResult BleServer::listen(const pv_config&) {
  return {PV_NATIVE_FAILURE, "BLE advertising failed to start (AdvertisementStatus=3, BluetoothError=0)"};
}
BleAcceptResult BleServer::accept() {
  throw TransportError(PV_NATIVE_FAILURE, "BLE relay ran after startup failed");
}
bool BleServer::connected() const { return false; }
bool BleServer::write_pending() const { return false; }
bool BleServer::close_client() { return true; }
int64_t BleServer::receive(uint8_t*, size_t) { return -1; }
size_t BleServer::send(const uint8_t*, size_t) { return 0; }
bool BleServer::close() { return true; }
} // namespace povad
