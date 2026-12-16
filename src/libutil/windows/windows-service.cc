#include "nix/util/windows-service.hh"
#include "nix/util/file-system.hh"
#include "nix/util/logging.hh"
#include "nix/util/system-error.hh"

#include <exception>
#include <optional>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace nix::windows {

/* `ServiceMain` and the control handler are plain callbacks, so what they
   need lives here, for the one service that a process runs. */
namespace {
struct Service
{
    std::filesystem::path logFile;
    fun<void()> run, stop;
    SERVICE_STATUS_HANDLE handle = nullptr;
    std::exception_ptr error;
};

std::optional<Service> service;
} // namespace

static void reportStatus(DWORD state, DWORD exitCode = NO_ERROR)
{
    SERVICE_STATUS status{
        .dwServiceType = SERVICE_WIN32_OWN_PROCESS,
        .dwCurrentState = state,
        .dwControlsAccepted =
            state == SERVICE_RUNNING ? DWORD{SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN} : DWORD{0},
        .dwWin32ExitCode = exitCode,
        .dwWaitHint = state == SERVICE_RUNNING || state == SERVICE_STOPPED ? DWORD{0} : DWORD{30000},
    };
    SetServiceStatus(service->handle, &status);
}

static DWORD WINAPI controlHandler(DWORD control, DWORD, void *, void *)
{
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        reportStatus(SERVICE_STOP_PENDING);
        try {
            service->stop();
        } catch (BaseError & e) {
            logError(e.info());
        }
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        return NO_ERROR;
    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

/* Standard output and error, and so those of the processes we start, to
   the end of `logFile`. The handle is never closed. */
static void redirectOutput(const std::filesystem::path & logFile)
{
    createDirs(logFile.parent_path());
    SECURITY_ATTRIBUTES inherit{.nLength = sizeof(SECURITY_ATTRIBUTES), .bInheritHandle = TRUE};
    HANDLE log = CreateFileW(
        logFile.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        &inherit,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (log == INVALID_HANDLE_VALUE)
        throw WinError("opening the service log file %s", PathFmt(logFile));
    SetStdHandle(STD_OUTPUT_HANDLE, log);
    SetStdHandle(STD_ERROR_HANDLE, log);
}

static void WINAPI serviceMain(DWORD, LPWSTR *)
{
    /* The name is ignored for a `SERVICE_WIN32_OWN_PROCESS` service. */
    service->handle = RegisterServiceCtrlHandlerExW(L"", controlHandler, nullptr);
    if (!service->handle) {
        service->error = std::make_exception_ptr(WinError("registering the service control handler"));
        return;
    }
    reportStatus(SERVICE_START_PENDING);
    try {
        redirectOutput(service->logFile);
        reportStatus(SERVICE_RUNNING);
        service->run();
    } catch (BaseError & e) {
        service->error = std::current_exception();
        logError(e.info());
    } catch (...) {
        service->error = std::current_exception();
    }
    reportStatus(SERVICE_STOPPED, service->error ? ERROR_SERVICE_SPECIFIC_ERROR : NO_ERROR);
}

void runAsService(const std::filesystem::path & logFile, fun<void()> run, fun<void()> stop)
{
    service.emplace(Service{.logFile = logFile, .run = std::move(run), .stop = std::move(stop)});

    SERVICE_TABLE_ENTRYW table[] = {{const_cast<LPWSTR>(L""), serviceMain}, {nullptr, nullptr}};
    if (!StartServiceCtrlDispatcherW(table))
        throw WinError("connecting to the Service Control Manager (was this started as a service?)");

    if (service->error)
        std::rethrow_exception(service->error);
}

} // namespace nix::windows
