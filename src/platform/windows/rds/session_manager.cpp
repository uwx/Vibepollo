/**
 * @file src/platform/windows/rds/session_manager.cpp
 * @brief Windows remote sessions that stream over Sunshine's protocol.
 */
// standard includes
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <format>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

// platform includes
#include <winsock2.h>
#include <Windows.h>

// lib includes
#include <openssl/rand.h>
#include <virtual_display/driver/control_client.h>
#include <virtual_display/driver/windows_control_client.h>
#include <virtual_display/driver/windows_control_protocol.h>
#include <virtual_display/rds/pipe_stream.h>

// local includes
#include "provider_input.h"
#include "registration.h"
#include "session_manager.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/windows/misc.h"
#include "src/platform/windows/service_constants.h"
#include "src/platform/windows/utf_utils.h"

namespace platf::rds {
  namespace wire = virtual_display::rds;
  namespace vdd = virtual_display::driver;
  using namespace std::literals;
  using clock_type = std::chrono::steady_clock;

  namespace {
    constexpr auto activation_timeout = 20s;
    constexpr auto device_timeout = 15s;
    constexpr auto device_reply_timeout = 3s;
    constexpr auto display_timeout = 10s;
    constexpr auto reconnect_grace = 60s;
    constexpr auto lease_interval = 3s;
    constexpr auto poll_interval = 50ms;

    struct display_mode_t {
      int width {};
      int height {};
      int refresh_millihz {};
      bool hdr {};

      bool operator==(const display_mode_t &) const = default;
    };

    template<class T>
    T random_value() {
      T value {};
      if (RAND_bytes(reinterpret_cast<unsigned char *>(&value), sizeof(value)) != 1) {
        throw std::runtime_error {"no random data"};
      }
      return value;
    }

    std::uint32_t physical_millimeters(const int pixels) {
      // 96 DPI, so Windows recommends 100% scaling at every resolution.
      return std::clamp(
        static_cast<std::uint32_t>(std::lround(pixels * 25.4 / 96.0)),
        vdd::kMinPhysicalSizeMillimeters,
        vdd::kMaxPhysicalSizeMillimeters
      );
    }

    /**
     * @brief The display a connection currently owns, on the device of one Windows session.
     */
    struct binding_t {
      std::uint32_t session_id {};
      std::uint64_t epoch {};
      display_mode_t mode {};
      std::unique_ptr<vdd::WindowsControlTransport> transport;
      vdd::CreateTemporaryDisplayOwnedRequest request {};

      std::optional<VDISPLAY::FramePushTarget> query() {
        vdd::FrameTransportTargetRequest target_request {};
        target_request.lease_id = request.display.lease_id;
        target_request.display_id = request.display.display_id;
        target_request.owner_capability = request.owner_capability;
        const auto target = vdd::ControlClient {*transport}.query_frame_transport_target(target_request);
        if (!target.ok()) {
          return std::nullopt;
        }
        VDISPLAY::FramePushTarget result {};
        result.driver_process_id = target.value.driver_process_id;
        result.lease_id = target.value.lease_id;
        result.display_id = target.value.display_id;
        result.display_generation = target.value.display_generation;
        result.width = target.value.width;
        result.height = target.value.height;
        result.format = target.value.format;
        result.color_space = target.value.color_space;
        result.adapter_luid_low_part = target.value.adapter_luid.low_part;
        result.adapter_luid_high_part = target.value.adapter_luid.high_part;
        result.owner_capability = request.owner_capability.bytes;
        return result;
      }

      bool feed() {
        vdd::LeaseRequest lease {};
        lease.lease_id = request.display.lease_id;
        lease.requested_timeout_ms = vdd::kDefaultLeaseTimeoutMs;
        return vdd::ControlClient {*transport}.feed_lease(lease).ok();
      }

      void remove() {
        vdd::LeaseDisplayRequest display {};
        display.lease_id = request.display.lease_id;
        display.display_id = request.display.display_id;
        (void) vdd::ControlClient {*transport}.remove_temporary_display(display);
      }
    };

    class connection_t;
    void forget(const connection_t &connection);
    void notify_ended(const std::string &client_uuid, std::uint64_t generation);

    /**
     * @brief One provider pipe, which is one connection to one Windows session at a time.
     * @details The reader thread follows the provider's messages. The worker thread owns the
     *          display: it follows the connection between sessions, feeds the driver lease and
     *          ends an abandoned connection. Both hold the connection alive.
     */
    class connection_t: public std::enable_shared_from_this<connection_t> {
    public:
      connection_t(std::unique_ptr<wire::PipeStream> pipe, const session_request_t &request):
          client_uuid {request.client_uuid},
          pipe_ {std::move(pipe)},
          generation_ {request.generation},
          mode_ {request.width, request.height, request.refresh_millihz, request.hdr} {
      }

      const std::string client_uuid;

      bool start(const session_request_t &request) {
        wire::HelloMessage hello {};
        hello.width = static_cast<std::uint32_t>(request.width);
        hello.height = static_cast<std::uint32_t>(request.height);
        hello.refresh_millihz = static_cast<std::uint32_t>(request.refresh_millihz);
        hello.address_family = request.client_address.find(':') == std::string::npos ? AF_INET : AF_INET6;
        const auto copy = [](auto &field, const std::string &text) {
          const auto wide = utf_utils::from_utf8(text);
          wire::copy_text(field, std::u16string {wide.begin(), wide.end()});
        };
        copy(hello.client_name, request.client_name);
        copy(hello.client_address, request.client_address);
        if (!pipe_->write(wire::encode(wire::MessageType::Hello, hello))) {
          return false;
        }
        std::thread {[self = shared_from_this()]() {
          self->read_messages();
        }}.detach();
        std::thread {[self = shared_from_this()]() {
          self->run();
        }}.detach();
        return true;
      }

      // Hands a live session to the client's next stream.
      bool adopt(const session_request_t &request) {
        std::lock_guard lock {mutex_};
        if (dead_) {
          return false;
        }
        generation_ = request.generation;
        abandoned_at_.reset();
        const display_mode_t requested {request.width, request.height, request.refresh_millihz, request.hdr};
        if (mode_ != requested) {
          mode_ = requested;
          // Capture must stop using the old ring even when the Windows session
          // ID is unchanged and the new display is already ready.
          ++epoch_;
        }
        changed_.notify_all();
        return true;
      }

      void abandon(const std::uint64_t generation) {
        std::lock_guard lock {mutex_};
        if (!dead_ && generation == generation_ && !abandoned_at_) {
          abandoned_at_ = clock_type::now();
          changed_.notify_all();
        }
      }

      activation_t wait_ready() {
        const auto deadline = clock_type::now() + activation_timeout;
        for (;;) {
          std::shared_ptr<binding_t> binding;
          {
            std::unique_lock lock {mutex_};
            if (!dead_ && !(input_ready_ && settled())) {
              changed_.wait_until(lock, deadline, [&]() {
                return dead_ || (input_ready_ && settled());
              });
            }
            if (dead_) {
              return {.retryable = false, .error = end_reason_};
            }
            if (input_ready_ && settled()) {
              binding = binding_;
            }
          }
          if (binding) {
            if (const auto ring = binding->query()) {
              return {
                .ready = true,
                .hdr = ring->format == 10u && ring->color_space == 1u,
                .output = "rds:" + client_uuid,
              };
            }
          }
          if (clock_type::now() >= deadline) {
            return {.retryable = true, .error = "Windows did not start the remote session in time"};
          }
          std::this_thread::sleep_for(poll_interval);
        }
      }

      /**
       * @brief End the connection. Only the first call has an effect.
       * @param notify Whether the stream still has to be told.
       */
      void finish(const std::string_view reason, const bool notify) {
        std::uint64_t generation {};
        {
          std::lock_guard lock {mutex_};
          if (dead_) {
            return;
          }
          dead_ = true;
          end_reason_ = reason;
          generation = generation_;
          changed_.notify_all();
        }
        BOOST_LOG(info) << "Windows Session of client "sv << client_uuid << " ended: "sv << reason;
        (void) pipe_->write(wire::encode(wire::MessageType::Bye));
        pipe_->close();
        forget(*this);
        if (notify) {
          notify_ended(client_uuid, generation);
        }
      }

      [[nodiscard]] bool alive() {
        std::lock_guard lock {mutex_};
        return !dead_;
      }

      [[nodiscard]] bool binding_current(const std::uint64_t binding) {
        std::lock_guard lock {mutex_};
        return !dead_ && settled() && binding_->epoch == binding;
      }

      std::optional<display_target_t> target() {
        std::shared_ptr<binding_t> binding;
        {
          std::lock_guard lock {mutex_};
          if (dead_ || !settled()) {
            return std::nullopt;
          }
          binding = binding_;
        }
        auto ring = binding->query();
        if (!ring) {
          return std::nullopt;
        }
        ring->open_control_device = [connection = weak_from_this(), session_id = binding->session_id]() -> void * {
          const auto self = connection.lock();
          DWORD native_error {};
          return self ? self->open_device(session_id, native_error) : nullptr;
        };
        return display_target_t {std::move(*ring), binding->epoch};
      }

      std::shared_ptr<input::sink_t> input_sink() {
        return alive() ? make_input_sink(pipe_) : nullptr;
      }

    private:
      // The bound display belongs to the current session and mode. Call with the lock held.
      [[nodiscard]] bool settled() const {
        return binding_ && binding_->epoch == epoch_ && binding_->mode == mode_;
      }

      /**
       * @brief A new handle to the display device of the session, or null.
       * @details The provider opens it: Windows refuses that to this process, which runs in the
       *          console's session.
       */
      HANDLE open_device(const std::uint32_t session_id, DWORD &native_error) {
        // One request at a time, because the next one invalidates the previous answer.
        std::lock_guard request_lock {device_mutex_};
        std::unique_lock lock {mutex_};
        const auto request = ++device_request_;
        device_reply_.reset();
        lock.unlock();
        if (!pipe_->write(wire::encode(wire::MessageType::OpenDevice, request))) {
          native_error = ERROR_BROKEN_PIPE;
          return nullptr;
        }
        lock.lock();
        if (!changed_.wait_for(lock, device_reply_timeout, [&]() {
              return dead_ || device_reply_;
            }) ||
            dead_) {
          native_error = ERROR_TIMEOUT;
          return nullptr;
        }
        const auto reply = *device_reply_;
        lock.unlock();
        if (reply.error || reply.session_id != session_id) {
          native_error = reply.error ? reply.error : ERROR_FILE_NOT_FOUND;
          return nullptr;
        }
        return pipe_->duplicate_from_server(reply.handle, native_error);
      }

      void read_messages() {
        wire::Message message;
        auto status = wire::PipeStream::ReadStatus::Message;
        std::uint32_t error_info {};
        while ((status = pipe_->read(message, INFINITE)) == wire::PipeStream::ReadStatus::Message) {
          const auto value = message.as<std::uint32_t>();
          switch (message.type) {
            case wire::MessageType::HelloAck:
              if (value != wire::kProviderProtocolVersion) {
                finish("Restart Windows to finish updating Windows Session", true);
                return;
              }
              break;
            case wire::MessageType::Session:
              {
                BOOST_LOG(info) << "Client "sv << client_uuid << " is connected to Windows session "sv << value;
                std::lock_guard lock {mutex_};
                session_id_ = value;
                ++epoch_;
                changed_.notify_all();
                break;
              }
            case wire::MessageType::Input:
              if (!value) {
                // There is no other way to type the password.
                finish("Windows did not accept the remote keyboard and mouse", true);
                return;
              }
              {
                std::lock_guard lock {mutex_};
                input_ready_ = true;
                changed_.notify_all();
              }
              break;
            case wire::MessageType::Logon:
              BOOST_LOG(info) << "Client "sv << client_uuid << " signed in to Windows session "sv << value;
              break;
            case wire::MessageType::Device:
              {
                const auto reply = message.as<wire::DeviceMessage>();
                std::lock_guard lock {mutex_};
                if (reply.request == device_request_) {
                  device_reply_ = reply;
                  changed_.notify_all();
                }
                break;
              }
            case wire::MessageType::Disconnect:
              BOOST_LOG(info) << "Windows is disconnecting client "sv << client_uuid << ", reason "sv << value;
              break;
            case wire::MessageType::Closed:
              finish(error_info ? std::format("Windows closed the remote session (reason 0x{:X})", error_info) : "Windows closed the remote session"s, true);
              return;
            case wire::MessageType::Error:
              {
                const auto error = message.as<wire::ErrorMessage>();
                if (error.stage == static_cast<std::uint32_t>(wire::ErrorStage::SetErrorInfo)) {
                  // Only explains a disconnection. Whether there is one is what Closed tells.
                  error_info = error.code;
                  break;
                }
                finish(std::format("Windows refused the remote session (stage {}, error 0x{:08X})", error.stage, error.code), true);
                return;
              }
            default:
              break;
          }
        }
        finish(
          status == wire::PipeStream::ReadStatus::Malformed ? "the Remote Desktop provider sent invalid data" : "Remote Desktop Services closed the connection",
          true
        );
      }

      void run() {
        try {
          own_display();
        } catch (const std::exception &e) {
          BOOST_LOG(error) << "Windows Session display worker failed: "sv << e.what();
          finish("Windows Session failed unexpectedly", true);
        }
      }

      void own_display() {
        bool renewed = false;
        std::unique_lock lock {mutex_};
        while (!dead_) {
          if (abandoned_at_ && clock_type::now() >= *abandoned_at_ + reconnect_grace) {
            lock.unlock();
            finish("the client did not return", true);
            return;
          }

          if (session_id_ && !settled()) {
            const auto session_id = *session_id_;
            const auto epoch = epoch_;
            const auto mode = mode_;
            const auto previous = std::exchange(binding_, nullptr);
            lock.unlock();
            // A device holds one monitor, so the old one has to go first. The device of a
            // session the connection has left goes away by itself.
            if (previous && previous->session_id == session_id) {
              previous->remove();
            }
            auto next = create_binding(session_id, epoch, mode);
            lock.lock();
            if (dead_ || epoch_ != epoch || mode_ != mode) {
              if (next) {
                next->remove();
              }
              continue;
            }
            if (!next) {
              lock.unlock();
              finish("Windows did not create a display for the remote session", true);
              return;
            }
            binding_ = std::move(next);
            changed_.notify_all();
            continue;
          }

          auto wake = clock_type::now() + lease_interval;
          if (abandoned_at_) {
            wake = std::min(wake, *abandoned_at_ + reconnect_grace);
          }
          const bool attention = changed_.wait_until(lock, wake, [&]() {
            return dead_ || (session_id_ && !settled());
          });
          if (attention || !binding_) {
            continue;
          }
          const auto binding = binding_;
          lock.unlock();
          const bool fed = binding->feed();
          lock.lock();
          if (fed) {
            renewed = false;
          } else if (!dead_ && binding_ == binding) {
            if (renewed) {
              lock.unlock();
              finish("the remote session's display stopped responding", true);
              return;
            }
            // The device may have restarted. A new epoch also makes capture reopen its ring.
            renewed = true;
            ++epoch_;
          }
        }
      }

      [[nodiscard]] bool superseded(const std::uint64_t epoch, const display_mode_t &mode) {
        std::lock_guard lock {mutex_};
        return dead_ || epoch_ != epoch || mode_ != mode;
      }

      std::shared_ptr<binding_t> create_binding(const std::uint32_t session_id, const std::uint64_t epoch, const display_mode_t &mode) {
        auto binding = std::make_shared<binding_t>();
        binding->session_id = session_id;
        binding->epoch = epoch;
        binding->mode = mode;

        const auto device_deadline = clock_type::now() + device_timeout;
        for (;;) {
          DWORD native_error {};
          if (const auto device = open_device(session_id, native_error)) {
            binding->transport = std::make_unique<vdd::WindowsControlTransport>(device);
            break;
          }
          if (superseded(epoch, mode)) {
            return nullptr;
          }
          if (clock_type::now() >= device_deadline) {
            BOOST_LOG(error) << "No display device appeared for Windows session "sv << session_id << ", error "sv << native_error;
            return nullptr;
          }
          std::this_thread::sleep_for(poll_interval);
        }

        vdd::ControlClient client {*binding->transport};
        if (const auto adapter = resolve_preferred_render_adapter(config::video.adapter_name, config::video.adapter_pnp_id)) {
          vdd::SetRenderAdapterRequest render {};
          render.adapter_luid = vdd::from_windows_luid(*adapter.luid);
          if (const auto result = client.set_render_adapter(render); !result.ok()) {
            BOOST_LOG(warning) << "The Windows Session display did not accept render adapter '"sv << adapter.description
                               << "', error "sv << result.native_error;
          }
        }

        auto &display = binding->request.display;
        display.lease_id = vdd::kMinOpaqueLeaseId | (random_value<std::uint64_t>() >> 8);
        display.display_id = random_value<std::uint64_t>() | 1;
        display.width = static_cast<std::uint32_t>(mode.width);
        display.height = static_cast<std::uint32_t>(mode.height);
        display.physical_width_mm = physical_millimeters(mode.width);
        display.physical_height_mm = physical_millimeters(mode.height);
        display.refresh_rate_millihz = static_cast<std::uint32_t>(mode.refresh_millihz);
        display.requested_timeout_ms = vdd::kDefaultLeaseTimeoutMs;
        display.flags = vdd::kCreateTemporaryDisplayFlagEphemeralIdentity |
                        (mode.hdr ? vdd::kCreateTemporaryDisplayFlagHdr : 0u);
        if (mode.hdr) {
          display.hdr_max_luminance_nits = vdd::kDefaultHdrMaxLuminanceNits;
        }
        constexpr auto name = "Windows Session"sv;
        std::copy(name.begin(), name.end(), display.display_name);
        binding->request.owner_capability = random_value<vdd::OwnerCapability>();

        const auto display_deadline = clock_type::now() + display_timeout;
        for (;;) {
          const auto created = client.create_temporary_display_owned(binding->request);
          if (created.ok()) {
            BOOST_LOG(info) << "Windows session "sv << session_id << " has a "sv << mode.width << 'x' << mode.height << " display"sv;
            return binding;
          }
          if (superseded(epoch, mode)) {
            return nullptr;
          }
          if (clock_type::now() >= display_deadline) {
            BOOST_LOG(error) << "Cannot create the display of Windows session "sv << session_id << ", error "sv << created.native_error;
            return nullptr;
          }
          std::this_thread::sleep_for(poll_interval);
        }
      }

      const std::shared_ptr<wire::PipeStream> pipe_;
      std::mutex mutex_;
      std::condition_variable changed_;
      std::uint64_t generation_ {};
      std::optional<clock_type::time_point> abandoned_at_;
      display_mode_t mode_ {};
      std::optional<std::uint32_t> session_id_;
      std::uint64_t epoch_ {};
      bool input_ready_ {};
      std::shared_ptr<binding_t> binding_;
      std::mutex device_mutex_;
      std::uint32_t device_request_ {};
      std::optional<wire::DeviceMessage> device_reply_;
      bool dead_ {};
      std::string end_reason_;
    };

    struct manager_t {
      std::mutex mutex;
      std::map<std::string, std::shared_ptr<connection_t>, std::less<>> connections;
      std::function<void(const std::string &, std::uint64_t)> ended_handler;
    };

    // Never destroyed: detached connection threads may outlive static destruction.
    manager_t &manager() {
      static auto *instance = new manager_t;
      return *instance;
    }

    // While the event is set, the service keeps this process running even when Windows moves the
    // console to a new session, as it does when a client takes over the console user's session.
    void publish_activity(const bool active) {
      const auto event = OpenEventW(EVENT_MODIFY_STATE, FALSE, service_launch::windows_session_active_event);
      if (!event) {
        return;  // not started by the service
      }
      (void) (active ? SetEvent(event) : ResetEvent(event));
      CloseHandle(event);
    }

    void forget(const connection_t &connection) {
      auto &state = manager();
      std::lock_guard lock {state.mutex};
      const auto entry = state.connections.find(connection.client_uuid);
      if (entry != state.connections.end() && entry->second.get() == &connection) {
        state.connections.erase(entry);
        publish_activity(!state.connections.empty());
      }
    }

    void notify_ended(const std::string &client_uuid, const std::uint64_t generation) {
      auto &state = manager();
      std::unique_lock lock {state.mutex};
      const auto handler = state.ended_handler;
      lock.unlock();
      if (handler) {
        handler(client_uuid, generation);
      }
    }

    std::shared_ptr<connection_t> find_client(const std::string_view client_uuid) {
      auto &state = manager();
      std::lock_guard lock {state.mutex};
      const auto entry = state.connections.find(client_uuid);
      return entry == state.connections.end() ? nullptr : entry->second;
    }

    std::shared_ptr<connection_t> find_output(const std::string_view output) {
      return is_rds_output(output) ? find_client(output.substr("rds:"sv.size())) : nullptr;
    }

    bool driver_supports_hdr() {
      const auto driver = vdd::open_first_control_device();
      if (!driver.ok()) {
        return false;
      }
      const auto version = vdd::ControlClient {*driver.transport}.query_protocol_version();
      return version.ok() && vdd::supports_temporary_display_hdr(version.value);
    }

    bool remote_desktop_enabled() {
      DWORD denied {1};
      DWORD size {sizeof(denied)};
      return RegGetValueW(
               HKEY_LOCAL_MACHINE,
               LR"(SYSTEM\CurrentControlSet\Control\Terminal Server)",
               L"fDenyTSConnections",
               RRF_RT_REG_DWORD,
               nullptr,
               &denied,
               &size
             ) == ERROR_SUCCESS &&
             denied == 0;
    }
  }  // namespace

  std::optional<std::string> unavailable_reason() {
#if defined(SUNSHINE_ENABLE_FRAME_PUSH_CAPTURE) && SUNSHINE_ENABLE_FRAME_PUSH_CAPTURE
    if (!config::video.windows_session_enabled) {
      return "Windows Session is turned off";
    }
    if (!is_windows_11_or_later()) {
      return "Windows Session needs Windows 11 or Windows Server 2025";
    }
    if (!is_running_as_system()) {
      return "Windows Session needs Vibepollo to run as a service";
    }
    if (!remote_desktop_enabled()) {
      return "Turn on Remote Desktop in Windows Settings first";
    }
    const auto driver = vdd::open_first_control_device();
    if (!driver.ok()) {
      return "The Vibepollo virtual display driver is not installed";
    }
    const auto version = vdd::ControlClient {*driver.transport}.query_protocol_version();
    if (!version.ok() || version.value.major != vdd::kProtocolVersionMajor || version.value.minor < 9) {
      return "Update the Vibepollo virtual display driver first";
    }
    return registration_problem();
#else
    return "This build does not support Windows Session";
#endif
  }

  activation_t activate(const session_request_t &request) {
    if (auto reason = unavailable_reason()) {
      return {.error = std::move(*reason)};
    }

    session_request_t effective = request;
    if (effective.hdr && !driver_supports_hdr()) {
      BOOST_LOG(warning) << "Windows Session HDR was requested, but the virtual display driver does not support HDR; using SDR"sv;
      effective.hdr = false;
    }
    auto connection = find_client(effective.client_uuid);
    if (!connection || !connection->adopt(effective)) {
      DWORD native_error {};
      auto pipe = wire::connect_provider(5000, native_error);
      if (!pipe) {
        BOOST_LOG(error) << "Cannot reach the Remote Desktop provider, error "sv << native_error;
        return {.retryable = true, .error = "Remote Desktop Services is not ready for Windows Session. Restart Windows if this continues"};
      }
      connection = std::make_shared<connection_t>(std::move(pipe), effective);
      {
        auto &state = manager();
        std::lock_guard lock {state.mutex};
        state.connections.insert_or_assign(effective.client_uuid, connection);
        publish_activity(true);
      }
      if (!connection->start(effective)) {
        connection->finish("the Remote Desktop provider closed the connection", false);
        return {.retryable = true, .error = "Remote Desktop Services closed the connection"};
      }
    }

    auto result = connection->wait_ready();
    if (!result.ready) {
      connection->finish(result.error, false);
    }
    return result;
  }

  void transport_lost(const std::string_view client_uuid, const std::uint64_t generation) {
    if (const auto connection = find_client(client_uuid)) {
      connection->abandon(generation);
    }
  }

  void release(const std::string_view client_uuid) {
    if (const auto connection = find_client(client_uuid)) {
      connection->finish("the host released it", false);
    }
  }

  void shutdown() {
    std::vector<std::shared_ptr<connection_t>> connections;
    {
      auto &state = manager();
      std::lock_guard lock {state.mutex};
      for (const auto &[_, connection] : state.connections) {
        connections.push_back(connection);
      }
    }
    for (const auto &connection : connections) {
      connection->finish("Vibepollo is shutting down", false);
    }
  }

  void on_session_ended(std::function<void(const std::string &, std::uint64_t)> handler) {
    auto &state = manager();
    std::lock_guard lock {state.mutex};
    state.ended_handler = std::move(handler);
  }

  bool alive(const std::string_view output) {
    const auto connection = find_output(output);
    return connection && connection->alive();
  }

  void fail(const std::string_view output, const std::string_view reason) {
    if (auto connection = find_output(output)) {
      // The caller may be a capture thread, which ending the stream waits for.
      std::thread {[connection = std::move(connection), reason = std::string {reason}]() {
        connection->finish(reason, true);
      }}.detach();
    }
  }

  std::optional<display_target_t> target(const std::string_view output) {
    const auto connection = find_output(output);
    return connection ? connection->target() : std::nullopt;
  }

  bool binding_current(const std::string_view output, const std::uint64_t binding) {
    const auto connection = find_output(output);
    return connection && connection->binding_current(binding);
  }

  std::shared_ptr<input::sink_t> input_sink(const std::string_view output) {
    const auto connection = find_output(output);
    return connection ? connection->input_sink() : nullptr;
  }
}  // namespace platf::rds
