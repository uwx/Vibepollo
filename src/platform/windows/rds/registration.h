/**
 * @file src/platform/windows/rds/registration.h
 * @brief Installs the Remote Desktop protocol provider that Windows Sessions need.
 */
#pragma once

// standard includes
#include <optional>
#include <string>

namespace platf::rds {
  /**
   * @brief Make Windows' provider registration match the setting, in the background.
   * @details Restarts Remote Desktop Services when that is needed and nobody is connected.
   *          Microsoft's own RDP listener is never changed.
   */
  void reconcile(bool enabled);

  /**
   * @brief Wait for a running reconcile, so that the process never exits with Remote Desktop
   *        Services stopped.
   */
  void finish_reconcile();

  /**
   * @brief What keeps the provider from working, as text for the user.
   */
  std::optional<std::string> registration_problem();

  /**
   * @brief Remove the provider, for the uninstaller.
   * @return A process exit code.
   */
  int unregister();
}  // namespace platf::rds
