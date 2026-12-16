#pragma once
///@file

#include "nix/util/fun.hh"

#include <filesystem>

namespace nix::windows {

/**
 * Run `run` as a Windows service in its own process (`SERVICE_WIN32_OWN_PROCESS`),
 * for the Service Control Manager, which must have started this process.
 *
 * A service has no console, so standard output and error are appended
 * to `logFile` (created with its parent directories), which processes we
 * start inherit too.
 *
 * The service is running while `run` runs. On `SERVICE_CONTROL_STOP` or
 * `SERVICE_CONTROL_SHUTDOWN`, `stop` is called (on another thread), and
 * should make `run` return soon. An exception from `run` is logged, makes
 * the service stop with an error, and is rethrown from here.
 */
void runAsService(const std::filesystem::path & logFile, fun<void()> run, fun<void()> stop);

} // namespace nix::windows
