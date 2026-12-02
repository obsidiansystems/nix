#include "nix/util/file-system.hh"
#include "nix/util/fs-sink.hh"
#include "nix/util/source-accessor.hh"
#include "nix/util/logging.hh"
#include "nix/util/signals.hh"
#include "nix/util/system-error.hh"

#include "../file-descriptor-private.hh"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <boost/format.hpp>
#include <chrono>

// Verify that our S_IFLNK polyfill doesn't conflict with Windows file type constants
static_assert((S_IFLNK & S_IFMT) == S_IFLNK, "S_IFLNK must fit within S_IFMT mask");
static_assert(S_IFLNK != S_IFDIR, "S_IFLNK must not equal S_IFDIR");
static_assert(S_IFLNK != S_IFREG, "S_IFLNK must not equal S_IFREG");
static_assert(S_IFLNK != S_IFCHR, "S_IFLNK must not equal S_IFCHR");

namespace nix {

void setWriteTime(
    const std::filesystem::path & path, time_t accessedTime, time_t modificationTime, std::optional<bool> optIsSymlink)
{
    // FIXME use `std::filesystem::last_write_time`.
    //
    // Would be nice to use std::filesystem unconditionally, but
    // doesn't support access time just modification time.
    //
    // System clock vs File clock issues also make that annoying.
    warn("Changing file times is not yet implemented on Windows, path is %s", PathFmt(path));
}

Result<AutoCloseFD, NativeError> openDirectory(const std::filesystem::path & path, FinalSymlink finalSymlink)
{
    return openResult(
        ::CreateFileW(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            /*lpSecurityAttributes=*/nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | (finalSymlink == FinalSymlink::Follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT),
            /*hTemplateFile=*/nullptr));
}

Result<AutoCloseFD, NativeError> openDirectoryTraversable(const std::filesystem::path & path, FinalSymlink finalSymlink)
{
    /* `FILE_TRAVERSE | FILE_READ_ATTRIBUTES` rather than `GENERIC_READ`,
       so as not to require `FILE_LIST_DIRECTORY`. `FILE_READ_ATTRIBUTES`
       is for `fstat`. `FILE_TRAVERSE` is the analogue of Unix search
       permission: traversal is normally not checked, because everyone
       has `SeChangeNotifyPrivilege` ("Bypass traverse checking") by
       default, but in case we lack it, relative opens with this handle
       as their root directory need it to have been granted. */
    return openResult(
        ::CreateFileW(
            path.c_str(),
            FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            /*lpSecurityAttributes=*/nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | (finalSymlink == FinalSymlink::Follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT),
            /*hTemplateFile=*/nullptr));
}

Result<AutoCloseFD, NativeError> openFileReadonly(const std::filesystem::path & path, FinalSymlink finalSymlink)
{
    return openResult(
        ::CreateFileW(
            path.c_str(),
            GENERIC_READ,
            /* Share writing too, as `open(O_RDONLY)` does not stop others
               from writing on Unix. Without it, a directory opened here (e.g.
               the store, by the store's accessor) cannot have anything
               renamed into it while this is open, since that opens the
               directory for writing. */
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            /*lpSecurityAttributes=*/nullptr,
            OPEN_EXISTING,
            /* `FILE_FLAG_BACKUP_SEMANTICS` so that directories can be opened
               too, like `open(O_RDONLY)` on Unix. */
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS
                | (finalSymlink == FinalSymlink::Follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT),
            /*hTemplateFile=*/nullptr));
}

Result<AutoCloseFD, NativeError>
openNewFileForWrite(const std::filesystem::path & path, [[maybe_unused]] mode_t mode, OpenNewFileForWriteParams params)
{
    return openResult(
        ::CreateFileW(
            path.c_str(),
            GENERIC_WRITE | (params.writeOnly ? 0 : GENERIC_READ),
            FILE_SHARE_READ | FILE_SHARE_DELETE,
            /*lpSecurityAttributes=*/nullptr,
            params.truncateExisting ? CREATE_ALWAYS : CREATE_NEW, /* TODO: Reparse points. */
            FILE_ATTRIBUTE_NORMAL,
            /*hTemplateFile=*/nullptr));
}

std::filesystem::path defaultTempDir()
{
    using namespace nix::windows;

    wchar_t buf[MAX_PATH + 1];
    DWORD len = GetTempPathW(MAX_PATH + 1, buf);
    if (len == 0 || len > MAX_PATH)
        throw WinError("getting default temporary directory");
    return std::filesystem::path(buf);
}

/**
 * Not `std::filesystem::remove_all`, for two reasons. Windows refuses to
 * delete a read-only file or directory, and every store path is read-only.
 * And libstdc++ does not know about symlinks on Windows, so it would descend
 * through a symlink to a directory and delete what it points to.
 *
 * So clear the read-only attribute as we go, delete reparse points
 * (symlinks, junctions) as the links they are, and only recurse into real
 * directories.
 */
static void deletePathInner(const std::filesystem::path & path, uint64_t & bytesFreed)
{
    using namespace nix::windows;

    checkInterrupt();

    WIN32_FILE_ATTRIBUTE_DATA info;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) {
        auto lastError = GetLastError();
        if (lastError == ERROR_FILE_NOT_FOUND || lastError == ERROR_PATH_NOT_FOUND)
            return;
        throw WinError(lastError, "getting attributes of %1%", PathFmt(path));
    }
    auto attrs = info.dwFileAttributes;

    if (attrs & FILE_ATTRIBUTE_READONLY)
        if (!SetFileAttributesW(path.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY))
            throw WinError("making %1% writable", PathFmt(path));

    bool isDir = attrs & FILE_ATTRIBUTE_DIRECTORY;

    if (isDir && !(attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        WIN32_FIND_DATAW entry;
        HANDLE find = FindFirstFileW((path / L"*").c_str(), &entry);
        if (find == INVALID_HANDLE_VALUE)
            throw WinError("listing %1%", PathFmt(path));
        std::vector<std::filesystem::path> children;
        do {
            std::wstring_view name{entry.cFileName};
            if (name != L"." && name != L"..")
                children.push_back(path / name);
        } while (FindNextFileW(find, &entry));
        auto lastError = GetLastError();
        FindClose(find);
        if (lastError != ERROR_NO_MORE_FILES)
            throw WinError(lastError, "listing %1%", PathFmt(path));
        for (auto & child : children)
            deletePathInner(child, bytesFreed);
    } else if (!isDir)
        bytesFreed += (uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;

    /* A symlink or junction to a directory is itself a directory, and is
       removed as one, without touching what it points to. */
    if (!(isDir ? RemoveDirectoryW(path.c_str()) : DeleteFileW(path.c_str())))
        throw WinError("deleting %1%", PathFmt(path));
}

void deletePath(const std::filesystem::path & path, uint64_t & bytesFreed)
{
    bytesFreed = 0;
    try {
        deletePathInner(path, bytesFreed);
    } catch (Error & e) {
        e.addTrace({}, "while recursively deleting %1%", PathFmt(path));
        throw;
    }
}

void deletePath(const std::filesystem::path & path)
{
    uint64_t dummy;
    deletePath(path, dummy);
}

std::filesystem::path descriptorToPath(Descriptor handle)
{
    using namespace nix::windows;

    std::vector<wchar_t> buf(0x100);
    DWORD dw = GetFinalPathNameByHandleW(handle, buf.data(), buf.size(), FILE_NAME_OPENED);
    if (dw == 0) {
        if (handle == GetStdHandle(STD_INPUT_HANDLE))
            return L"<stdin>";
        if (handle == GetStdHandle(STD_OUTPUT_HANDLE))
            return L"<stdout>";
        if (handle == GetStdHandle(STD_ERROR_HANDLE))
            return L"<stderr>";
        return (boost::wformat(L"<unnnamed handle %X>") % handle).str();
    }
    if (dw > buf.size()) {
        buf.resize(dw);
        if (GetFinalPathNameByHandleW(handle, buf.data(), buf.size(), FILE_NAME_OPENED) != dw - 1)
            throw WinError("GetFinalPathNameByHandleW");
        dw -= 1;
    }
    return std::filesystem::path{std::wstring{buf.data(), dw}};
}

time_t windows::fileTimeToUnixTime(const FILETIME & ft)
{
    ULARGE_INTEGER ull;
    ull.LowPart = ft.dwLowDateTime;
    ull.HighPart = ft.dwHighDateTime;

    // file_clock on Windows matches FILETIME's epoch (1601-01-01) and resolution (100ns)
    auto fileTP = std::chrono::file_clock::time_point{std::chrono::file_clock::duration{ull.QuadPart}};

    auto sysTP = std::chrono::clock_cast<std::chrono::system_clock>(fileTP);
    return std::chrono::system_clock::to_time_t(sysTP);
}

void windows::statFromFileInfo(
    PosixStat & st,
    DWORD dwFileAttributes,
    const FILETIME & ftCreationTime,
    const FILETIME & ftLastAccessTime,
    const FILETIME & ftLastWriteTime,
    DWORD nFileSizeHigh,
    DWORD nFileSizeLow,
    DWORD nNumberOfLinks)
{
    memset(&st, 0, sizeof(st));

    /* Determine file type */
    if (dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        st.st_mode = S_IFLNK | 0777;
    } else if (dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        st.st_mode = S_IFDIR | 0755;
    } else {
        st.st_mode = S_IFREG | 0644;
    }

    /* File size (only meaningful for regular files) */
    st.st_size = (static_cast<int64_t>(nFileSizeHigh) << 32) | nFileSizeLow;

    /* Timestamps */
    st.st_atime = fileTimeToUnixTime(ftLastAccessTime);
    st.st_mtime = fileTimeToUnixTime(ftLastWriteTime);
    st.st_ctime = fileTimeToUnixTime(ftCreationTime);

    st.st_nlink = nNumberOfLinks;
    /* https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/stat-functions?view=msvc-170
       matches the regular windows stat functions. */
    st.st_uid = 0;
    st.st_gid = 0;
}

static std::filesystem::path executableStreamPath(const std::filesystem::path & path)
{
    OsString s = path.native();
    s += L':';
    s += windows::executableStreamName;
    return std::filesystem::path{std::move(s)};
}

void windows::markExecutable(Descriptor fd)
{
    auto stream = executableStreamPath(descriptorToPath(fd));
    HANDLE h = CreateFileW(
        stream.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        CREATE_ALWAYS,
        0,
        NULL);
    if (h == INVALID_HANDLE_VALUE)
        throw WinError("marking %s executable", PathFmt(descriptorToPath(fd)));
    CloseHandle(h);
}

bool windows::isMarkedExecutable(const std::filesystem::path & path)
{
    return GetFileAttributesW(executableStreamPath(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool windows::isMarkedExecutable(Descriptor fd)
{
    /* Ask the handle for its streams rather than go by its path, which may
       have changed since it was opened. Each entry is variable length. */
    std::vector<std::byte> buf(16 * 1024);
    while (!GetFileInformationByHandleEx(fd, FileStreamInfo, buf.data(), buf.size())) {
        auto lastError = GetLastError();
        /* No streams at all, as for a directory. */
        if (lastError == ERROR_HANDLE_EOF)
            return false;
        if (lastError != ERROR_MORE_DATA || buf.size() > 16 * 1024 * 1024)
            throw WinError(lastError, "listing the streams of %s", PathFmt(descriptorToPath(fd)));
        buf.resize(buf.size() * 2);
    }
    std::wstring wanted = L":";
    wanted += executableStreamName;
    wanted += L":$DATA";
    for (size_t off = 0;;) {
        auto * info = reinterpret_cast<FILE_STREAM_INFO *>(buf.data() + off);
        std::wstring_view name{info->StreamName, info->StreamNameLength / sizeof(wchar_t)};
        if (name == wanted)
            return true;
        if (!info->NextEntryOffset)
            return false;
        off += info->NextEntryOffset;
    }
}

static PosixStat statFromFileInfo(const WIN32_FILE_ATTRIBUTE_DATA & attrData)
{
    using namespace nix::windows;

    PosixStat st;
    statFromFileInfo(
        st,
        attrData.dwFileAttributes,
        attrData.ftCreationTime,
        attrData.ftLastAccessTime,
        attrData.ftLastWriteTime,
        attrData.nFileSizeHigh,
        attrData.nFileSizeLow);
    return st;
}

PosixStat lstat(const std::filesystem::path & path)
{
    using namespace nix::windows;

    WIN32_FILE_ATTRIBUTE_DATA attrData;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attrData))
        throw WinError("getting status of %s", PathFmt(path));
    auto st = statFromFileInfo(attrData);
    if (S_ISREG(st.st_mode) && isMarkedExecutable(path))
        st.st_mode |= 0111;
    return st;
}

std::optional<PosixStat> maybeLstat(const std::filesystem::path & path)
{
    using namespace nix::windows;

    WIN32_FILE_ATTRIBUTE_DATA attrData;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attrData)) {
        auto lastError = GetLastError();
        if (lastError == ERROR_FILE_NOT_FOUND || lastError == ERROR_PATH_NOT_FOUND)
            return std::nullopt;
        throw WinError(lastError, "getting status of %s", PathFmt(path));
    }
    auto st = statFromFileInfo(attrData);
    if (S_ISREG(st.st_mode) && isMarkedExecutable(path))
        st.st_mode |= 0111;
    return st;
}

void movePath(const std::filesystem::path & src, const std::filesystem::path & dst)
{
    using namespace nix::windows;

    try {
        renameFile(src, dst);
    } catch (WinError & e) {
        if (e.lastError != ERROR_SHARING_VIOLATION)
            throw;
        /* Something keeps the source's directory tree from being renamed even
           though nothing inside it is open exclusively, typically a handle with
           only attribute access, which sharing checks ignore but which still
           pins its directory. Copying needs no rename of the tree, so copy, as
           for a move across devices, and delete the source as best we can. */
        debug("renaming %1% to %2% kept failing, copying instead", PathFmt(src), PathFmt(dst));
        {
            auto sink = RestoreSink::forPath(dst, /*startFsync=*/false);
            copyRecursive(*makeFSSourceAccessor(src), CanonPath::root, sink);
        }
        try {
            deletePath(src);
        } catch (Error & e) {
            debug("cannot delete %1% after copying it: %2%", PathFmt(src), e.msg());
        }
    }
}

void renameFile(const std::filesystem::path & src, const std::filesystem::path & dst)
{
    using namespace nix::windows;

    /* Something else, typically an antivirus scanner looking at files just
       written, may briefly hold a file open, and renaming a directory fails
       while anything in it is open. So retry a sharing violation or a denied
       access for a moment, as e.g. Cargo and npm do, before giving up. */
    DWORD delayMs = 10;
    for (DWORD waitedMs = 0;; waitedMs += delayMs, delayMs = std::min<DWORD>(delayMs * 2, 500)) {
        /* TODO: FileRenameInformationEx with FILE_RENAME_POSIX_SEMANTICS? */
        if (::MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING))
            return;
        auto lastError = GetLastError();
        if ((lastError != ERROR_SHARING_VIOLATION && lastError != ERROR_ACCESS_DENIED) || waitedMs >= 2000)
            throw WinError(lastError, "renaming %1% to %2%", PathFmt(src), PathFmt(dst));
        debug("renaming %1% to %2% failed (%3%), retrying in %4% ms", PathFmt(src), PathFmt(dst), lastError, delayMs);
        checkInterrupt();
        Sleep(delayMs);
    }
}

void createDir(const std::filesystem::path & path, [[maybe_unused]] mode_t mode)
{
    using namespace nix::windows;

    if (!::CreateDirectoryW(path.c_str(), nullptr))
        throw WinError("creating directory %s", PathFmt(path));
}

} // namespace nix
