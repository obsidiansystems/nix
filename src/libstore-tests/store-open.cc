#include <gtest/gtest.h>

#include "nix/store/store-open.hh"
#include "nix/store/store-reference.hh"
#include "nix/store/local-store.hh"
#include "nix/store/uds-remote-store.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/users.hh"
#include "nix/store/globals.hh"
#include "nix/util/file-system.hh"
#include "nix/util/finally.hh"

namespace nix {

TEST(StoreOpen, resolveStoreConfig_auto_default)
{
    // Save original settings
    //
    // TODO: resolveStoreConfig should not depend on global settings;
    // the test should not have to override them.
    auto originalStateDir = settings.nixStateDir;
    Finally restoreStateDir([&]() { settings.nixStateDir = originalStateDir; });

    // Set up a temporary writable state directory
    auto tmpDir = createTempDir();
    AutoDelete delTmpDir(tmpDir, true);
    auto stateDir = tmpDir / "var/nix";
    createDirs(stateDir);
    settings.nixStateDir = stateDir;

    StoreReference ref{
        .variant = StoreReference::Auto{},
        .params = {},
    };

    auto config = resolveStoreConfig(std::move(ref));

    // With a writable state directory and no daemon socket, "auto" should resolve to LocalStore
    auto * localConfig = dynamic_cast<LocalStore::Config *>(config.get());
    ASSERT_NE(localConfig, nullptr);
    EXPECT_EQ(localConfig->getStateDir(), stateDir);
}

TEST(StoreOpen, resolveStoreConfig_auto_withParams)
{
    // Create a temporary directory with a writable state directory
    auto tmpDir = createTempDir();
    AutoDelete delTmpDir(tmpDir, true);
    auto stateDir = tmpDir / "var/nix";
    createDirs(stateDir);

    StoreReference ref{
        .variant = StoreReference::Auto{},
        .params = {{"state", stateDir.string()}},
    };

    auto config = resolveStoreConfig(std::move(ref));

    // With a writable state directory and no daemon socket, "auto" should resolve to LocalStore
    auto * localConfig = dynamic_cast<LocalStore::Config *>(config.get());
    ASSERT_NE(localConfig, nullptr);
    EXPECT_EQ(localConfig->getStateDir(), stateDir);
}

/**
 * A state directory we may add files to is not enough for `auto` to pick
 * the local store: on Windows every user may add files to subdirectories
 * of `C:\ProgramData`, but not write the big lock an administrator made.
 * Such a user should get the daemon.
 */
TEST(StoreOpen, resolveStoreConfig_auto_readOnlyBigLock)
{
    if (isRootUser())
        GTEST_SKIP() << "root may write read-only files";
    if (getEnvOs(OS_STR("NIX_DAEMON_SOCKET_PATH")))
        GTEST_SKIP() << "NIX_DAEMON_SOCKET_PATH is set";

    auto tmpDir = createTempDir();
    AutoDelete delTmpDir(tmpDir, true);
    auto stateDir = tmpDir / "var/nix";
    createDirs(stateDir / "db");
    createDirs(stateDir / "daemon-socket");
    writeFile(stateDir / "daemon-socket" / "socket", "");
    auto bigLock = stateDir / "db" / "big-lock";
    writeFile(bigLock, "");
    std::filesystem::permissions(bigLock, std::filesystem::perms::owner_read);
    Finally restore([&] { std::filesystem::permissions(bigLock, std::filesystem::perms::owner_all); });

    StoreReference ref{
        .variant = StoreReference::Auto{},
        .params = {{"state", stateDir.string()}},
    };

    auto config = resolveStoreConfig(std::move(ref));

    auto * udsConfig = dynamic_cast<UDSRemoteStore::Config *>(config.get());
    ASSERT_NE(udsConfig, nullptr);
    EXPECT_EQ(udsConfig->path, stateDir / "daemon-socket" / "socket");
}

} // namespace nix
