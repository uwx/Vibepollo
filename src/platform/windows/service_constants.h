#pragma once

namespace platf::service_launch {
  inline constexpr wchar_t launched_by_service_env_var[] = L"SUNSHINE_LAUNCHED_BY_SERVICE";
  // Created by the service, set by Sunshine.exe while a client is connected to a Windows Session.
  inline constexpr wchar_t windows_session_active_event[] = LR"(Global\VibepolloWindowsSessionActive)";
}
