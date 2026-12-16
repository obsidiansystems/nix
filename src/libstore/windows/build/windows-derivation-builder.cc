#include "nix/store/build/derivation-builder.hh"
#include "build/derivation-builder-impl.hh"
#include "nix/store/build/derivation-env-desugar.hh"
#include "nix/store/builtins.hh"
#include "nix/store/local-store.hh"
#include "nix/store/globals.hh"
#include "nix/util/file-system.hh"
#include "nix/util/logging.hh"
#include "nix/util/windows-async-pipe.hh"
#include "nix/util/os-string.hh"
#include "nix/util/processes.hh"
#include "nix/util/system-error.hh"
#include "nix/util/signals.hh"
#include "nix/util/socket.hh"
#include "nix/util/unix-domain-socket.hh"
#include "nix/store/daemon.hh"

#include <nlohmann/json.hpp>
#include <thread>

#include <windows.h>

namespace nix {

namespace {

/** The builder's stdin. */
AutoCloseFD openNullDevice()
{
    using namespace nix::windows;

    SECURITY_ATTRIBUTES sa{
        .nLength = sizeof(SECURITY_ATTRIBUTES),
        .lpSecurityDescriptor = nullptr,
        .bInheritHandle = TRUE,
    };
    AutoCloseFD fd = CreateFileW(
        L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (!fd)
        throw WinError("cannot open NUL device for the builder's stdin");
    return fd;
}

/**
 * Quote one argument per the `CommandLineToArgvW` rules: backslashes are
 * literal unless they precede a quote, where they double.
 *
 * Like `windowsEscape`, which is also not exported.
 */
OsString escapeArg(OsString arg)
{
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == OsString::npos)
        return arg;

    OsString out;
    out += L'"';
    for (auto it = arg.begin();; ++it) {
        size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            /* Escape trailing backslashes so they do not escape the closing
               quote. */
            out.append(backslashes * 2, L'\\');
            break;
        } else if (*it == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out += *it;
        } else {
            out.append(backslashes, L'\\');
            out += *it;
        }
    }
    out += L'"';
    return out;
}

/**
 * A minimal, unsandboxed `DerivationBuilder` for Windows: enough to run a
 * builder and register its outputs, and no more. Missing, relative to Unix:
 *
 * - no sandbox, chroot, or filesystem isolation
 * - no build user; the builder runs as whoever ran Nix
 * - no network isolation
 * - recursive Nix serves a daemon on a socket in the build directory, as on
 *   Unix, but without a sandbox restricting what the builder sees
 * - no repairing valid outputs
 * - builtin builders run on a thread, so their own log goes to our logger
 *   and they cannot be killed
 *
 * Registering the outputs is `DerivationBuilderImpl::registerOutputs`, the
 * same code Unix runs, so reference scanning and the `allowedReferences`
 * checks do apply. Without a sandbox the scratch paths are the final ones,
 * so it finds nothing to rewrite.
 */
class WindowsDerivationBuilderImpl : public DerivationBuilderImpl
{
public:

    WindowsDerivationBuilderImpl(
        std::shared_ptr<BuildingStore> store,
        std::shared_ptr<DerivationBuilderCallbacks> miscMethods,
        DerivationBuilderParams params)
        : DerivationBuilderImpl{store, std::move(miscMethods), std::move(params)}
    {
    }

    /**
     * The job object the builder runs in, set to kill it when this handle is
     * closed, so that it dies with us rather than outliving the daemon.
     */
    AutoCloseFD job;

    /* --- RestrictionContext --- */

    const StorePathSet & originalPaths() override
    {
        return inputPaths;
    }

    /* As on Unix: the inputs, and what recursive Nix calls added during the
       build, once added */
    bool isAllowed(const StorePath & path) override
    {
        if (inputPaths.count(path))
            return true;
        auto state(state_.lock());
        auto iter = state->addedPaths.find(path);
        if (iter == state->addedPaths.end())
            return false;
        return iter->second.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    }

    bool isAllowed(const DrvOutput & id) override
    {
        return state_.lock()->addedDrvOutputs.count(id);
    }

    bool shouldModifySandbox() override
    {
        /* There is no sandbox to modify. */
        return false;
    }

    void submitOutput(const SingleDerivedPath & path, const OutputName & output) override;

    void addDependencyImpl(const StorePath &) override
    {
        /* Without a sandbox, a path added to the store is already visible to
           the builder, as on Unix without one. */
    }

    /* --- DerivationBuilder --- */

    AutoCloseFD startBuild() override;
    BuilderExit unprepareBuild() override;

    void cleanupBuild(bool force) override
    {
        deletePath(tmpDir);
    }

    bool killChild() override;

private:

    /**
     * Remove a path a previous build left behind. Store paths are read-only, and
     * Windows honours that attribute on delete where POSIX goes by directory
     * permission, so it has to be cleared first.
     */
    void deleteStalePath(const std::filesystem::path & path);

    /** The builder's environment block. Not inherited from the parent. */
    OsString makeEnvBlock();

    /**
     * Start the builder. Sets `pid`.
     *
     * @param builderPipe The pipe for the builder's merged
     * stdout/stderr. Its write side is closed once the builder has it.
     */
    void spawnBuilder(windows::AsyncPipe & builderPipe);

    /** Where a floating content-addressed output is built before `registerOutputs` moves it. */
    StorePath makeFallbackPath(OutputNameView outputName);
    /** Where an output that is already valid is built again (`--check`, `--repair`). */
    StorePath makeFallbackPath(const StorePath & path);

    /**
     * Run a builtin builder (`builtin:fetchurl` and the like) on
     * `builtinThread`. Unix forks and calls it in the child; Windows cannot
     * fork, so it runs in this process. Its log output goes to our logger
     * rather than the build log, but its error, if any, goes into the build
     * log, followed by EOF, just as a builder process's would.
     *
     * @param builderPipe As for `spawnBuilder`. The thread takes its write
     * side, and closing that is the EOF.
     */
    void startBuiltin(windows::AsyncPipe & builderPipe);

    std::thread builtinThread;

    /** The builtin builder's exit code, once `builtinThread` is done. */
    int builtinStatus = 0;

    /* --- Recursive Nix, as on Unix (`UnixDerivationBuilderImpl::startDaemon`) --- */

    /** Whether the builder submits its outputs over the daemon (`builder-rpc-v0`). */
    bool usingSubmitted = false;

    /**
     * Serve a Nix daemon to the builder on a socket in the build directory, for
     * `recursive-nix` and `builder-rpc-v0`. Sets `daemonSocketPath` for the
     * builder's environment.
     */
    void startDaemon();

    /** Stop the daemon `startDaemon` started, if any, and wait for its threads. */
    void stopDaemon();

    AutoCloseFD daemonSocket;
    std::filesystem::path daemonSocketPath;
    std::thread daemonThread;

    struct DaemonWorkerState
    {
        std::thread thread;
        ref<std::atomic_flag> done;
    };

    std::vector<DaemonWorkerState> daemonWorkerThreads;

public:

    ~WindowsDerivationBuilderImpl()
    {
        /* A thread still joinable at destruction calls `std::terminate`. */
        if (builtinThread.joinable())
            builtinThread.join();
        try {
            stopDaemon();
        } catch (...) {
            ignoreExceptionInDestructor();
        }
    }
};

void WindowsDerivationBuilderImpl::submitOutput(const SingleDerivedPath & path, const OutputName & output)
{
    auto submittedOutputs(this->submittedOutputs.lock());

    auto * opaque = std::get_if<SingleDerivedPath::Opaque>(&path.raw());
    if (!opaque)
        throw Error(
            "Attempted to submit Built path '%s' for output '%s'.\n"
            " Only Opaque paths are supported, see https://github.com/NixOS/nix/issues/12727",
            path.to_string(*store),
            output);

    if (submittedOutputs->contains(output))
        throw Error(
            "Attempted to submit duplicate output '%s' (old '%s', new '%s')",
            output,
            store->printStorePath(*get(*submittedOutputs, output)),
            store->printStorePath(opaque->path));

    submittedOutputs->insert_or_assign(output, opaque->path);
}

void WindowsDerivationBuilderImpl::startDaemon()
{
    if (usingSubmitted)
        experimentalFeatureSettings.require(Xp::DynamicDerivations);
    else
        experimentalFeatureSettings.require(Xp::RecursiveNix);

    auto storeForDaemon = this->store->makeRecursiveNixStore(*this);

    state_.lock()->addedPaths.clear();

    daemonSocketPath = tmpDir / ".nix-socket";
    daemonSocket = createUnixDomainSocket(daemonSocketPath, 0600);

    auto recursiveFlag =
        usingSubmitted ? daemon::RecursiveFlag::RecursiveSubmitted : daemon::RecursiveFlag::Recursive;

    daemonThread = std::thread([this, storeForDaemon, recursiveFlag]() {
        while (true) {
            /* Accept a connection. `stopDaemon` closing the socket ends this. */
            Socket remoteSocket = accept(toSocket(daemonSocket.get()), nullptr, nullptr);
            if (remoteSocket == INVALID_SOCKET) {
                if (WSAGetLastError() == WSAEINTR)
                    continue;
                break;
            }
            AutoCloseFD remote = fromSocket(remoteSocket);

            debug("received daemon connection");

            auto doneFlag = make_ref<std::atomic_flag>();

            auto workerThread =
                std::thread([this, doneFlag, storeForDaemon, remote{std::move(remote)}, recursiveFlag]() {
                    try {
                        miscMethods->processDaemonConnection(
                            storeForDaemon, FdSource(remote.get()), FdSink(remote.get()), *this, recursiveFlag);
                        debug("terminated daemon connection");
                    } catch (const Interrupted &) {
                        debug("interrupted daemon connection");
                    } catch (...) {
                        /* An exception escaping the thread would `std::terminate`. */
                        ignoreExceptionExceptInterrupt();
                    }

                    doneFlag->test_and_set(std::memory_order_relaxed);
                });

            daemonWorkerThreads.push_back(
                DaemonWorkerState{
                    .thread = std::move(workerThread),
                    .done = std::move(doneFlag),
                });

            /* Prune finished workers eagerly. */
            for (auto it = daemonWorkerThreads.begin(); it != daemonWorkerThreads.end();) {
                if (it->done->test(std::memory_order_relaxed) && it->thread.joinable()) {
                    it->thread.join();
                    it = daemonWorkerThreads.erase(it);
                } else
                    ++it;
            }
        }

        debug("daemon shutting down");
    });
}

void WindowsDerivationBuilderImpl::stopDaemon()
{
    /* Winsock has no `shutdown` that wakes a blocked `accept`; closing the
       listening socket does, with an error that ends the accept loop. */
    if (daemonSocket) {
        closesocket(toSocket(daemonSocket.release()));
    }

    if (daemonThread.joinable())
        daemonThread.join();

    for (auto & [thread, doneFlag] : daemonWorkerThreads)
        thread.join();
    daemonWorkerThreads.clear();
}

void WindowsDerivationBuilderImpl::deleteStalePath(const std::filesystem::path & path)
{
    if (!std::filesystem::exists(std::filesystem::symlink_status(path)))
        return;

    /* `DeleteFileW` refuses a read-only file, so clear it here and below. */
    auto clearReadOnly = [](const std::filesystem::path & p) {
        auto wide = p.native();
        auto attrs = GetFileAttributesW(wide.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY))
            SetFileAttributesW(wide.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
    };

    clearReadOnly(path);
    if (std::filesystem::is_directory(std::filesystem::symlink_status(path)))
        for (auto & entry : std::filesystem::recursive_directory_iterator{path})
            clearReadOnly(entry.path());

    deletePath(path);
}

OsString WindowsDerivationBuilderImpl::makeEnvBlock()
{
    OsStringMap env;

    /* For runtime strings; fixed names use `OS_STR`, which widens at compile time. */
    auto os = [](std::string_view s) { return string_to_os_string(s); };

    /* Built from scratch rather than inherited. This is why `spawnProgram` is not
       used below: it merges the parent's environment. */
    env[OS_STR("NIX_BUILD_TOP")] = tmpDir.native();
    env[OS_STR("TMP")] = tmpDir.native();
    env[OS_STR("TEMP")] = tmpDir.native();
    env[OS_STR("TMPDIR")] = tmpDir.native();
    env[OS_STR("TEMPDIR")] = tmpDir.native();
    env[OS_STR("PWD")] = tmpDir.native();
    env[OS_STR("NIX_STORE")] = os(store->storeDir);
    /* The daemon `startDaemon` serves, if any. Not a `unix://` URL in NIX_REMOTE:
       a Windows path is not one; the daemon store reads the socket path from here. */
    if (!daemonSocketPath.empty()) {
        env[OS_STR("NIX_REMOTE")] = OS_STR("daemon");
        env[OS_STR("NIX_DAEMON_SOCKET_PATH")] = daemonSocketPath.native();
    }
    /* Many programs look for the user's profile, which a build has none of. */
    env[OS_STR("USERPROFILE")] = tmpDir.native();

    /* The maximum number of cores to utilize for parallel building. */
    env[OS_STR("NIX_BUILD_CORES")] = os(fmt(
        "%d",
        settings.getLocalSettings().buildCores ? settings.getLocalSettings().buildCores : settings.getDefaultCores()));

    /* Most Windows programs, `cmd.exe` included, will not start without these, and
       system tools live outside the store so `PATH` is needed to find them at all.
       Impure: a derivation sees whatever else is on the builder's `PATH`. */
    for (std::string_view name :
         {"SystemRoot",
          "SystemDrive",
          "windir",
          "COMSPEC",
          "PATHEXT",
          /* Windows' own spelling. Under `PATH`, nu keeps the inherited
             value beside the `Path` it derives, and its children see a stale one. */
          "Path",
          "NUMBER_OF_PROCESSORS",
          "OS",
          "PROCESSOR_ARCHITECTURE",
          "PROCESSOR_ARCHITEW6432"})
        if (auto value = getEnvOs(os(name)))
            env[os(name)] = *value;

    /* The derivation's own environment wins over all of the above, names compared without
       case as Windows does: an inherited `Path` beside a derivation's `PATH` would leave
       children seeing whichever comes first. */
    for (auto & [name, entry] : desugaredEnv.variables) {
        auto wide = os(name);
        std::erase_if(env, [&](auto & kv) { return kv.first != wide && _wcsicmp(kv.first.c_str(), wide.c_str()) == 0; });
    }
    for (auto & [name, entry] : desugaredEnv.variables)
        env[os(name)] = entry.prependBuildDirectory ? (tmpDir / os(entry.value)).native()
                                                    : os(rewriteStrings(entry.value, inputRewrites));

    OsString block;
    for (auto & [name, value] : env) {
        block += name;
        block += L'=';
        block += value;
        block += L'\0';
    }
    /* An environment block is terminated by a second NUL. */
    block += L'\0';

    return block;
}

void WindowsDerivationBuilderImpl::spawnBuilder(windows::AsyncPipe & builderPipe)
{
    using namespace nix::windows;

    /* The child must not inherit the side we read from. */
    setHandleInheritability(builderPipe.readSide.get(), false);
    setHandleInheritability(builderPipe.writeSide.get(), true);

    AutoCloseFD stdIn = openNullDevice();

    STARTUPINFOW startInfo = {0};
    startInfo.cb = sizeof(startInfo);
    startInfo.dwFlags = STARTF_USESTDHANDLES;
    startInfo.hStdInput = stdIn.get();
    startInfo.hStdOutput = builderPipe.writeSide.get();
    startInfo.hStdError = builderPipe.writeSide.get();

    OsString cmdline = escapeArg(string_to_os_string(std::string_view{drv.builder}));
    for (auto & arg : drv.args) {
        cmdline += L' ';
        cmdline += escapeArg(string_to_os_string(rewriteStrings(arg, inputRewrites)));
    }

    auto envBlock = makeEnvBlock();

    PROCESS_INFORMATION procInfo = {0};
    if (CreateProcessW(
            /* The executable is given in the command line. */
            NULL,
            cmdline.data(),
            NULL,
            NULL,
            /* Inherit handles, so the child gets the pipe. */
            TRUE,
            /* No console window pops up for console builders. */
            CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | CREATE_NO_WINDOW,
            envBlock.data(),
            tmpDir.native().c_str(),
            &startInfo,
            &procInfo)
        == 0)
        throw WinError("CreateProcessW failed for builder '%s'", drv.builder);

    /* Held locally until the child is fully set up, so that the failure paths
       below can tear it down without `Pid` also doing so. */
    AutoCloseFD processHandle = procInfo.hProcess;
    AutoCloseFD thread = procInfo.hThread;

    /* Put the child in a job object so it dies with us rather than leaking.
       Without this a runaway builder outlives the daemon. */
    job = AutoCloseFD{CreateJobObjectW(NULL, NULL)};
    if (!job) {
        TerminateProcess(processHandle.get(), 1);
        throw WinError("cannot create job object for builder");
    }
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)) == FALSE) {
            TerminateProcess(processHandle.get(), 1);
            throw WinError("cannot set up job object for builder");
        }
    }
    if (AssignProcessToJobObject(job.get(), processHandle.get()) == FALSE) {
        TerminateProcess(processHandle.get(), 1);
        throw WinError("cannot assign builder to job object");
    }
    if (ResumeThread(thread.get()) == (DWORD) -1) {
        TerminateProcess(processHandle.get(), 1);
        throw WinError("cannot resume builder");
    }

    pid = std::move(processHandle);

    /* We do not write to the builder's output, and holding the write side open
       would mean never seeing EOF. */
    builderPipe.writeSide.close();
}

void WindowsDerivationBuilderImpl::startBuiltin(windows::AsyncPipe & builderPipe)
{
    BuiltinBuilderContext ctx{
        .drv = drv,
        .hashedMirrors = settings.getLocalSettings().hashedMirrors,
        .tmpDirInSandbox = tmpDir,
    };

    /* Unlike Unix, we leave `netrcData` and `caFileData` empty: in this
       process the builtin already sees our netrc and CA settings, and given
       either it would point those global settings at copies in the build
       directory, which goes away after the build. */

    for (auto & [name, path] : scratchOutputs)
        ctx.outputs.insert_or_assign(name, store->printStorePath(path));

    std::string builtinName = drv.builder.substr(8);
    auto builtin = get(RegisterBuiltinBuilder::builtinBuilders(), builtinName);
    if (!builtin)
        throw Error("unsupported builtin builder '%1%'", builtinName);

    /* The thread owns the write side: `builderPipe` is the caller's local,
       gone once `startBuild` returns. */
    builtinThread = std::thread(
        [this, ctx = std::move(ctx), builtin = *builtin, writeSide = std::move(builderPipe.writeSide)]() mutable {
            try {
                builtin(ctx);
                builtinStatus = 0;
            } catch (std::exception & e) {
                try {
                    writeFull(writeSide.get(), e.what() + std::string("\n"), false);
                } catch (...) {
                }
                builtinStatus = 1;
            }
            /* EOF on the log pipe is what tells the worker we are done. */
            writeSide.close();
        });
}

StorePath WindowsDerivationBuilderImpl::makeFallbackPath(OutputNameView outputName)
{
    /* The same bogus path type as Unix, so it cannot collide with a real one. */
    auto pathType = "rewrite:" + std::string(drvPath.to_string()) + ":name:" + std::string(outputName);
    return store->makeStorePath(pathType, Hash(HashAlgorithm::SHA256), outputPathName(drv.name, outputName));
}

StorePath WindowsDerivationBuilderImpl::makeFallbackPath(const StorePath & path)
{
    auto pathType = "rewrite:" + std::string(drvPath.to_string()) + ":" + std::string(path.to_string());
    return store->makeStorePath(pathType, Hash(HashAlgorithm::SHA256), path.name());
}

AutoCloseFD WindowsDerivationBuilderImpl::startBuild()
{
    /* There are no build users to contend over, so this never has to ask the
       caller to retry. */

    for (auto & [name, status] : initialOutputs) {
        if (!status.known) {
            /* A floating content-addressed output: build at a placeholder path
               and let `registerOutputs` hash it, rewrite self references and
               move it to its final path, as Unix does. */
            auto scratchPath = makeFallbackPath(name);
            /* The same path every attempt: what a failed one left there would
               otherwise be in the next one's way. */
            deleteStalePath(store->toRealPath(scratchPath));
            scratchOutputs.insert_or_assign(name, scratchPath);
            inputRewrites[hashPlaceholder(name)] = store->printStorePath(scratchPath);
            continue;
        }
        /* Without a sandbox, a valid path (or, when repairing, any present
           one) cannot be built over in place. As Unix without a sandbox, build
           at a fallback path, with the real hash rewritten to its hash in what
           the builder sees; `registerOutputs` then checks or moves it. */
        if (status.known->isPresent() && (buildMode == bmRepair || status.known->isValid())) {
            auto scratchPath = makeFallbackPath(status.known->path);
            deleteStalePath(store->toRealPath(scratchPath));
            scratchOutputs.insert_or_assign(name, scratchPath);
            /* A floating output with a realisation is known too, but the builder
               still sees its placeholder. */
            inputRewrites[hashPlaceholder(name)] = store->printStorePath(scratchPath);
            inputRewrites[std::string(status.known->path.hashPart())] = std::string(scratchPath.hashPart());
            continue;
        }
        /* Without a sandbox there is nowhere else to build, so the scratch
           path is the final one and `registerOutputs` has nothing to rewrite. */
        scratchOutputs.insert_or_assign(name, status.known->path);
        inputRewrites[hashPlaceholder(name)] = store->printStorePath(status.known->path);
    }

    /* A fresh build directory per attempt. */
    tmpDir = createTempDir(defaultTempDir(), "nix-build");

    /* The files that "passAsFile", structured attrs and the like refer to,
       by names relative to the build directory. The scratch paths have
       backslashes, which `.attrs.json` needs escaped. */
    StringMap jsonRewrites;
    for (auto & [from, to] : inputRewrites) {
        auto quoted = nlohmann::json(to).dump();
        jsonRewrites.emplace(from, quoted.substr(1, quoted.size() - 2));
    }
    for (const auto & [fileName, value] : desugaredEnv.extraFiles)
        writeFile(
            tmpDir / OsFilename::fromPathThrowing(std::filesystem::path(fileName)).path(),
            rewriteStrings(value, fileName == ".attrs.json" ? jsonRewrites : inputRewrites));

    /* Clear anything a previous failed build left at the output paths, but
       never a valid output being checked: that one builds elsewhere. */
    for (auto & [name, status] : initialOutputs)
        if (status.known && get(scratchOutputs, name) && *get(scratchOutputs, name) == status.known->path)
            deleteStalePath(store->toRealPath(status.known->path));

    /* Serve a Nix daemon to the builder for recursive Nix calls, as on Unix. */
    auto requiredFeatures = drvOptions.getRequiredSystemFeatures(drv);
    usingSubmitted = requiredFeatures.count(drvFeatureBuilderRpcV0);
    if (usingSubmitted && !type(drv).isCA())
        throw Error("The builder-rpc-v0 feature may only be used with content-addressing derivations");
    if (usingSubmitted || requiredFeatures.count("recursive-nix"))
        startDaemon();

    miscMethods->openLogFile();

    /* The builder's merged stdout/stderr. An overlapped pipe, so that
       the read side can be handed to Boost.Asio. */
    windows::AsyncPipe builderPipe;
    builderPipe.createAsyncPipe();

    if (drv.isBuiltin())
        startBuiltin(builderPipe);
    else
        spawnBuilder(builderPipe);

    return std::move(builderPipe.readSide);
}

bool WindowsDerivationBuilderImpl::killChild()
{
    /* A builtin builder is a thread here, which cannot be killed. */
    if (!pid)
        return false;

    /* `Pid::kill` terminates and then reaps. Windows has no signals, so there
       is no gentler option to try first. */
    pid.kill();

    return true;
}

BuilderExit WindowsDerivationBuilderImpl::unprepareBuild()
{
    /* The caller only gets here once the log pipe hit EOF, which means the
       builder closed its handles. Reap anyway, so the exit code is settled. */
    int exitCode;
    if (builtinThread.joinable()) {
        builtinThread.join();
        exitCode = builtinStatus;
    } else
        exitCode = pid.wait();

    stopDaemon();

    miscMethods->closeLogFile();

    return {.status = exitCode};
}

} // namespace

DerivationBuilderUnique makeDerivationBuilder(
    std::shared_ptr<BuildingStore> store,
    std::shared_ptr<DerivationBuilderCallbacks> miscMethods,
    DerivationBuilderParams params)
{
    return DerivationBuilderUnique{new WindowsDerivationBuilderImpl{store, std::move(miscMethods), std::move(params)}};
}

void DerivationBuilderDeleter::operator()(DerivationBuilder * builder) noexcept
{
    delete builder;
}

} // namespace nix
