// Copyright (C) 2025 Vincent Hamp
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

#include "service.hpp"
#include <lwip/sockets.h>
#include <ztl/string.hpp>
#include "drv/anlg/convert.hpp"
#include "drv/led/bug.hpp"
#include "log.h"
#include "mem/nvs/settings.hpp"
#include "utility.hpp"

namespace mw::roco::z21 {

using namespace std::literals;

/// \todo document
Service::Service() {
  task.create(ztl::make_trampoline(this, &Service::taskFunction));
}

/// \todo document
void Service::dcc(std::shared_ptr<z21::server::intf::Dcc> dcc_service) {
  _dcc_service = dcc_service;
}

/// \todo document
/// \bug if the socket closes for any reason we're fucked, there must be some
/// way to detect such cases and restart the socket in the Frontend?
esp_err_t Service::socket(intf::http::Message& msg) {
  switch (msg.type) {
    case HTTPD_WS_TYPE_BINARY: {
      _ws_sock_fds.insert(msg.sock_fd);

      //
      sockaddr_in dest_addr_ip4;
      socklen_t socklen{sizeof(dest_addr_ip4)};
      if (getpeername(msg.sock_fd,
                      std::bit_cast<sockaddr*>(&dest_addr_ip4),
                      &socklen) < 0) {
        LOGD("getpeername failed %s", strerror(errno));
        return ESP_FAIL;
      }

      //
      std::lock_guard lock{_internal_mutex};
      receive({msg.sock_fd, std::bit_cast<sockaddr*>(&dest_addr_ip4), socklen},
              msg.payload);
      execute();
      break;
    }
    case HTTPD_WS_TYPE_CLOSE:
      /// \todo implicit power off here if there are no more clients registered?
      _ws_sock_fds.erase(msg.sock_fd);
      break;
    default: break;
  }

  return ESP_OK;
}

/// \todo document
[[noreturn]] void Service::taskFunction(void*) {
  std::array<uint8_t, Z21_MAX_PAYLOAD_SIZE> stack;
  sockaddr_in dest_addr_ip4;
  socklen_t socklen{sizeof(dest_addr_ip4)};

  for (;;) {
    fd_set readfds{};
    for (auto sock_fd : intf::udp::sock_fds) FD_SET(sock_fd, &readfds);
    if (auto const nfds{*std::ranges::max_element(intf::udp::sock_fds) + 1};
        select(nfds, &readfds, NULL, NULL, NULL) < 0) {
      LOGE("select failed %s", strerror(errno));
      vTaskDelay(pdMS_TO_TICKS(task.timeout));
      continue;
    }

    for (auto sock_fd : intf::udp::sock_fds) {
      if (!FD_ISSET(sock_fd, &readfds)) continue;

      if (auto const len{recvfrom(sock_fd,
                                  data(stack),
                                  size(stack) - 1uz,
                                  0,
                                  reinterpret_cast<sockaddr*>(&dest_addr_ip4),
                                  &socklen)};
          len < 0) {
        LOGE("recvfrom failed %s", strerror(errno));
        vTaskDelay(pdMS_TO_TICKS(task.timeout));
      } else {
        std::lock_guard lock{_internal_mutex};
        receive({sock_fd, reinterpret_cast<sockaddr*>(&dest_addr_ip4), socklen},
                {data(stack), static_cast<size_t>(len)});
        execute();
      }
    }
  }
}

/// \todo document
void Service::transmit(z21::Socket const& sock,
                       std::span<uint8_t const> datasets) {
  //
  if (_ws_sock_fds.contains(sock.fd)) {
    if (auto const err{httpd_queue_work(new intf::http::Message{
          .sock_fd = sock.fd,
          .type = HTTPD_WS_TYPE_BINARY,
          .payload = {cbegin(datasets), cend(datasets)},
        })})
      LOGD("httpd_queue_work failed %s", esp_err_to_name(err));
  }
  //
  else if (sendto(sock.fd,
                  std::bit_cast<char*>(data(datasets)),
                  size(datasets),
                  0,
                  std::bit_cast<sockaddr*>(&sock.addr),
                  sock.len) < 0)
    LOGE("sendto failed %s", strerror(errno));
}

/// \todo document
std::array<uint8_t, 6uz> Service::mac() const { return drv::eth::mac; }

/// \todo document
z21::IpSettings Service::ipSettings() const {
  using namespace drv::eth;
  return {.address = {static_cast<uint8_t>(ip_info.ip.addr >> 0u),
                      static_cast<uint8_t>(ip_info.ip.addr >> 8u),
                      static_cast<uint8_t>(ip_info.ip.addr >> 16u),
                      static_cast<uint8_t>(ip_info.ip.addr >> 24u)},
          .netmask = {static_cast<uint8_t>(ip_info.netmask.addr >> 0u),
                      static_cast<uint8_t>(ip_info.netmask.addr >> 8u),
                      static_cast<uint8_t>(ip_info.netmask.addr >> 16u),
                      static_cast<uint8_t>(ip_info.netmask.addr >> 24u)},
          .gateway = {static_cast<uint8_t>(ip_info.gw.addr >> 0u),
                      static_cast<uint8_t>(ip_info.gw.addr >> 8u),
                      static_cast<uint8_t>(ip_info.gw.addr >> 16u),
                      static_cast<uint8_t>(ip_info.gw.addr >> 24u)}};
}

/// \todo document
bool Service::trackPower(bool on) {
  return trackPower(on, State::DCCOperations);
}

/// \todo document
bool Service::stop() {
  if (state.load() == State::DCCOperations) {
    _dcc_service->locoEStop(0u);
    return true;
  } else return false;
}

/// \todo document
int32_t Service::serialNumber() const {
  return static_cast<int32_t>(little_endian_data2uint32(data(drv::wifi::mac)));
}

/// \todo document
void Service::logoff(z21::Socket const& sock) {
  printf("%s\n", __PRETTY_FUNCTION__);
  /// \todo should this broadcast stop? if there are no more clients?
  if (empty(clients())) std::ignore = trackPower(false);
}

/// \todo document
[[nodiscard]] z21::SystemState& Service::systemState() {
  using namespace drv::anlg;

  auto& sys_state{ServerBase::systemState()};

  // Currents
  if (CurrentMeasurement meas; xQueuePeek(currents_queue.handle, &meas, 0u))
    sys_state.main_current = sys_state.prog_current = measurement2mA(meas);
  if (CurrentMeasurement meas;
      xQueuePeek(filtered_current_queue.handle, &meas, 0u))
    sys_state.filtered_main_current = measurement2mA(meas);

  // Temperature
  if (TemperatureQueue::value_type temp;
      xQueuePeek(temperature_queue.handle, &temp, 0u))
    sys_state.temperature = temp;

  // Voltages
  if (SupplyVoltageMeasurement meas;
      xQueuePeek(supply_voltages_queue.handle, &meas, 0u))
    sys_state.supply_voltage = measurement2mV(meas).value();
  if (VccVoltageMeasurement meas;
      xQueuePeek(vcc_voltages_queue.handle, &meas, 0u))
    sys_state.vcc_voltage = measurement2mV(meas).value();

  // Central state
  switch (state.load()) {
    // Can't have track voltage if short
    case State::ShortCircuit:
      sys_state.central_state |= z21::CentralState::ShortCircuit;
      sys_state.central_state |= z21::CentralState::TrackVoltageOff;
      break;

    // Can't be programming mode if off
    case State::Suspending: [[fallthrough]];
    case State::Suspended:
      sys_state.central_state &= ~z21::CentralState::ProgrammingModeActive;
      sys_state.central_state |= z21::CentralState::TrackVoltageOff;
      break;

    // Normally already covered by `LAN_X_SET_TRACK_POWER_ON`
    case State::DCCOperations:
      sys_state.central_state &= ~(z21::CentralState::TrackVoltageOff | //
                                   z21::CentralState::ShortCircuit |    //
                                   z21::CentralState::ProgrammingModeActive);
      break;

    // Pretend everything else is programming mode
    default:
      sys_state.central_state |= z21::CentralState::ProgrammingModeActive;
      break;
  }

  return ServerBase::systemState();
}

/// \todo document
z21::CommonSettings Service::commonSettings() {
  mem::nvs::Settings nvs;
  return {.enable_railcom = nvs.getDccBiDiBitDuration() > 0u,
          .programming_type = static_cast<z21::CommonSettings::ProgrammingType>(
            nvs.getDccProgrammingType()),
          .ext_settings = static_cast<z21::CommonSettings::ExtFlags>(
            nvs.getDccAccessoryFlags())};
}

/// \todo document
void Service::commonSettings(z21::CommonSettings const& common_settings) {
  mem::nvs::Settings nvs;
  if (common_settings.enable_railcom != (nvs.getDccBiDiBitDuration() > 0u))
    nvs.setDccBiDiBitDuration(common_settings.enable_railcom ? 60u : 0u);
  nvs.setDccProgrammingType(common_settings.programming_type);
  nvs.setDccAccessoryFlags(common_settings.ext_settings);
}

/// \todo document
z21::MmDccSettings Service::mmDccSettings() {
  using namespace drv::anlg;

  mem::nvs::Settings nvs;

  decltype(z21::MmDccSettings::main_track_voltage) voltage{};
  if (VccVoltageMeasurement meas;
      xQueuePeek(vcc_voltages_queue.handle, &meas, 0u))
    voltage = measurement2mV(meas).value();

  return {
    .startup_reset_package_count = nvs.getDccStartupResetPacketCount(),
    .continue_reset_packet_count = nvs.getDccContinueResetPacketCount(),
    .program_package_count = nvs.getDccProgramPacketCount(),
    .bit_verify_to_one = nvs.getDccBitVerifyTo1(),
    .short_circuit_main_track = static_cast<uint8_t>(
      ztl::lerp<int32_t>(nvs.getCurrentShortCircuitTime(), 1, 255, 255, 20)),
    .programming_ack_current = nvs.getDccProgrammingAckCurrent(),
    .flags = static_cast<z21::MmDccSettings::Flags>(nvs.getDccLocoFlags()),
    .main_track_voltage = voltage,
    .programming_voltage = voltage};
}

/// \todo document
void Service::mmDccSettings(z21::MmDccSettings const& mm_dcc_settings) {
  mem::nvs::Settings nvs;
  nvs.setDccStartupResetPacketCount(
    mm_dcc_settings.startup_reset_package_count);
  nvs.setDccContinueResetPacketCount(
    mm_dcc_settings.continue_reset_packet_count);
  nvs.setDccProgramPacketCount(mm_dcc_settings.program_package_count);
  nvs.setDccBitVerifyTo1(mm_dcc_settings.bit_verify_to_one);
  nvs.setDccProgrammingAckCurrent(mm_dcc_settings.programming_ack_current);
  nvs.setDccLocoFlags((mm_dcc_settings.flags & 0xF0u) |
                      z21::MmDccSettings::Flags::DccOnly);
}

/// \todo document
void Service::locoEStop(uint16_t loco_addr) {
  _dcc_service->locoEStop(loco_addr);
}

/// \todo document
void Service::locoPurge(uint16_t loco_addr) {
  _dcc_service->locoPurge(loco_addr);
}

/// \todo document
z21::LocoInfo Service::locoInfo(uint16_t loco_addr) {
  return _dcc_service->locoInfo(loco_addr);
}

/// \todo document
z21::LocoEntry Service::locoEntry(uint16_t loco_addr) {
  return _dcc_service->locoEntry(loco_addr);
}

/// \todo document
void Service::locoEntry(uint16_t loco_addr, z21::LocoEntry loco_entry) {
  _dcc_service->locoEntry(loco_addr, loco_entry);
}

/// \todo document
void Service::locoDrive(uint16_t loco_addr,
                        z21::LocoInfo::SpeedSteps speed_steps,
                        uint8_t rvvvvvvv) {
  _dcc_service->locoDrive(loco_addr, speed_steps, rvvvvvvv);
}

/// \todo document
void Service::locoFunction(uint16_t loco_addr, uint32_t mask, uint32_t state) {
  _dcc_service->locoFunction(loco_addr, mask, state);
}

/// \todo document
z21::LocoInfo::Mode Service::locoMode(uint16_t loco_addr) {
  return _dcc_service->locoMode(loco_addr);
}

/// \todo document
void Service::locoMode(uint16_t loco_addr, z21::LocoInfo::Mode mode) {
  _dcc_service->locoMode(loco_addr, mode);
}

/// \todo document
z21::TurnoutInfo Service::turnoutInfo(uint16_t accy_addr) {
  return _dcc_service->turnoutInfo(accy_addr);
}

/// \todo document
z21::AccessoryInfo Service::accessoryInfo(uint16_t accy_addr) {
  return _dcc_service->accessoryInfo(accy_addr);
}

/// \todo document
void Service::turnout(uint16_t accy_addr, bool p, bool a, bool q) {
  _dcc_service->turnout(accy_addr, p, a, q);
}

/// \todo document
void Service::accessory(uint16_t accy_addr, uint8_t dddddddd) {
  _dcc_service->accessory(accy_addr, dddddddd);
}

/// \todo document
z21::TurnoutInfo::Mode Service::turnoutMode(uint16_t accy_addr) {
  return _dcc_service->turnoutMode(accy_addr);
}

/// \todo document
void Service::turnoutMode(uint16_t accy_addr, z21::TurnoutInfo::Mode mode) {
  _dcc_service->turnoutMode(accy_addr, mode);
}

/// \todo document
bool Service::cvRead(uint16_t cv_addr) {
  return (state.load() == State::DCCService ||
          trackPower(true, State::DCCService)) &&
         _dcc_service->cvRead(cv_addr);
}

/// \todo document
bool Service::cvWrite(uint16_t cv_addr, uint8_t byte) {
  return (state.load() == State::DCCService ||
          trackPower(true, State::DCCService)) &&
         _dcc_service->cvWrite(cv_addr, byte);
}

/// \todo document
void Service::cvPomRead(uint16_t loco_addr, uint16_t cv_addr) {
  _dcc_service->cvPomRead(loco_addr, cv_addr);
}

/// \todo document
void Service::cvPomWrite(uint16_t loco_addr, uint16_t cv_addr, uint8_t byte) {
  _dcc_service->cvPomWrite(loco_addr, cv_addr, byte);
}

/// \todo document
void Service::cvPomAccessoryRead(uint16_t accy_addr, uint16_t cv_addr, bool c) {
  _dcc_service->cvPomAccessoryRead(accy_addr, cv_addr, c);
}

/// \todo document
void Service::cvPomAccessoryWrite(uint16_t accy_addr,
                                  uint16_t cv_addr,
                                  uint8_t byte,
                                  bool c) {
  _dcc_service->cvPomAccessoryWrite(accy_addr, cv_addr, byte, c);
}

/// \todo document
z21::RailComData Service::railComData(uint16_t loco_addr) {
  return _dcc_service->railComData(loco_addr);
}

/// \todo document
bool Service::trackPower(bool on, State desired_dcc_state) {
  if (on) {
    switch (state.load()) {
      // Clear errors
      case State::ShortCircuit:
        state.store(State::Suspended);
        drv::led::bug(false);
        [[fallthrough]];

      // Wait for suspending to complete
      case State::Suspending:
        while (state.load() != State::Suspended)
          vTaskDelay(pdMS_TO_TICKS(task.timeout));
        [[fallthrough]];

      // Switch to desired state
      case State::Suspended:
        while (xTaskGetHandle("drv::out::track::dcc"))
          vTaskDelay(pdMS_TO_TICKS(task.timeout));
        if (auto expected{State::Suspended};
            state.compare_exchange_strong(expected, desired_dcc_state))
          LOGI_TASK_CREATE(dcc::task);
        else assert(false);
        return true;

      // Already running
      case State::DCCOperations: return true;

      // Currently not possible
      default: return false;
    }
  } else {
    auto expected{State::DCCOperations};
    state.compare_exchange_strong(expected, State::Suspending);
    expected = State::DCCService;
    state.compare_exchange_strong(expected, State::Suspending);
    return true;
  }
}

/// \todo document
// void Service::log(char const* str) { printf("%s\n", str); }

} // namespace mw::roco::z21
