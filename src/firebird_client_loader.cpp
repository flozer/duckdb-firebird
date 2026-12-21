#include "firebird_client_loader.hpp"

#include "duckdb/common/exception.hpp"

#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#else
  #include <dlfcn.h>
#endif

namespace duckdb {

#ifdef _WIN32
using LibHandle = HMODULE;
static LibHandle PlatformOpen(const char *name) {
    const std::string s(name);
    if (s.find_first_of("\\/") == std::string::npos) {
        // Bare name (fbclient.dll): the standard DLL search order.
        return LoadLibraryA(name);
    }
    // A path (DUCKDB_FIREBIRD_CLIENT_LIBRARY): resolve dependencies from
    // the DLL's own folder first, like a Firebird install or kit lays them
    // out (Firebird 3 ships msvcr100.dll, zlib1.dll and ICU next to
    // fbclient.dll). Plain LoadLibraryA searches the application's folder
    // instead, so loading such a fbclient.dll by path failed with "The
    // specified module could not be found" unless its folder was also on
    // PATH. LOAD_WITH_ALTERED_SEARCH_PATH needs an absolute path.
    char full[MAX_PATH] = {};
    DWORD n = GetFullPathNameA(name, MAX_PATH, full, nullptr);
    if (n == 0 || n >= MAX_PATH) {
        return LoadLibraryA(name);
    }
    return LoadLibraryExA(full, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}
static void *PlatformSym(LibHandle handle, const char *sym) {
    return reinterpret_cast<void *>(GetProcAddress(handle, sym));
}
static std::string PlatformOpenError() {
    DWORD err = GetLastError();
    char buf[256] = {};
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, err, 0, buf, sizeof(buf), nullptr);
    return std::string(buf);
}
#else
using LibHandle = void *;
static LibHandle PlatformOpen(const char *name) {
    return dlopen(name, RTLD_NOW | RTLD_GLOBAL);
}
static void *PlatformSym(LibHandle handle, const char *sym) {
    return dlsym(handle, sym);
}
static std::string PlatformOpenError() {
    const char *err = dlerror();
    return err ? std::string(err) : std::string("(no dlerror() detail available)");
}
#endif

// Platform-specific default candidates, ordered by what users
// typically have installed. On Linux libfbclient.so.2 is the
// canonical SONAME that distros symlink; libfbclient.so without a
// version suffix is the dev-package symlink. Windows ships
// fbclient.dll (MS runtime) and fbclient_ms.dll (older MSVC).
static std::vector<std::string> DefaultLibraryCandidates() {
#ifdef _WIN32
    std::vector<std::string> names {"fbclient.dll", "fbclient_ms.dll"};
    // The Firebird installer doesn't put its folder on PATH, so the bare
    // names miss a default install (#150). Try its default folders too,
    // newest first; a folder that isn't there is skipped.
    // ponytail: fixed version list, add a version here when Firebird ships one.
    if (const char *pf = std::getenv("ProgramFiles")) {
        for (const char *v : {"6", "5", "4", "3"}) {
            names.push_back(std::string(pf) + "\\Firebird\\Firebird_" + v + "_0\\fbclient.dll");
        }
    }
    return names;
#elif defined(__APPLE__)
    return {"libfbclient.dylib"};
#else
    return {"libfbclient.so.2", "libfbclient.so"};
#endif
}

static void BindSymbols(FirebirdClientApi &api,
                         LibHandle handle,
                         const std::string &source) {
#define BIND(sym)                                                              \
    do {                                                                        \
        api.sym = reinterpret_cast<decltype(api.sym)>(                          \
            PlatformSym(handle, #sym));                                         \
        if (!api.sym) {                                                         \
            throw IOException(                                                  \
                "Firebird client library loaded from '" + source +              \
                "' is missing the '" #sym "' symbol. The library looks too "    \
                "old or is not a Firebird build.");                             \
        }                                                                       \
    } while (0)

    BIND(isc_attach_database);
    BIND(isc_detach_database);
    BIND(isc_start_transaction);
    BIND(isc_rollback_transaction);
    BIND(isc_transaction_info);
    BIND(isc_dsql_allocate_statement);
    BIND(isc_dsql_prepare);
    BIND(isc_dsql_describe);
    BIND(isc_dsql_describe_bind);
    BIND(isc_dsql_execute);
    BIND(isc_dsql_execute_immediate);
    BIND(isc_dsql_fetch);
    BIND(isc_dsql_free_statement);
    BIND(isc_open_blob2);
    BIND(isc_close_blob);
    BIND(isc_cancel_blob);
    BIND(isc_get_segment);
    BIND(isc_sqlcode);
    BIND(fb_interpret);
    BIND(isc_database_info);
    BIND(isc_dsql_sql_info);
    BIND(isc_commit_transaction);
    BIND(isc_create_blob2);
    BIND(isc_put_segment);
    // Optional: Firebird 4+ batched writes (IBatch) only.
    api.fb_get_master_interface = reinterpret_cast<decltype(api.fb_get_master_interface)>(
        PlatformSym(handle, "fb_get_master_interface"));
    api.fb_get_statement_interface = reinterpret_cast<decltype(api.fb_get_statement_interface)>(
        PlatformSym(handle, "fb_get_statement_interface"));
    api.fb_get_transaction_interface = reinterpret_cast<decltype(api.fb_get_transaction_interface)>(
        PlatformSym(handle, "fb_get_transaction_interface"));
    // Optional: only firebird_health().client_version uses it.
    api.isc_get_client_version = reinterpret_cast<decltype(api.isc_get_client_version)>(
        PlatformSym(handle, "isc_get_client_version"));
    // Optional: without it an interrupted query waits for the server, as
    // before (FirebirdConnection::CancelOperation checks it).
    api.fb_cancel_operation = reinterpret_cast<decltype(api.fb_cancel_operation)>(
        PlatformSym(handle, "fb_cancel_operation"));
#undef BIND
}

const FirebirdClientApi &fbapi() {
    static std::mutex load_lock;
    static bool loaded = false;
    static FirebirdClientApi api{};

    std::lock_guard<std::mutex> g(load_lock);
    if (loaded) {
        return api;
    }

    std::vector<std::string> tried;

    // 1. DUCKDB_FIREBIRD_CLIENT_LIBRARY explicit override. When set
    //    non-empty, it is authoritative: a failed load throws instead
    //    of silently falling back to the platform defaults, so the
    //    user gets a deterministic error pointing at the path they
    //    actually supplied.
    if (const char *env = std::getenv("DUCKDB_FIREBIRD_CLIENT_LIBRARY")) {
        if (env[0] != '\0') {
            auto h = PlatformOpen(env);
            if (h) {
                BindSymbols(api, h, env);
                loaded = true;
                return api;
            }
            std::string open_err = PlatformOpenError();
            throw IOException(
                std::string("DUCKDB_FIREBIRD_CLIENT_LIBRARY is set to '") +
                env + "' but that file could not be loaded. Check the path "
                "and that the binary matches this process architecture. "
                "Underlying error: " + open_err);
        }
    }

    // 2. Platform defaults, in install-likelihood order.
    for (const auto &name : DefaultLibraryCandidates()) {
        if (auto h = PlatformOpen(name.c_str())) {
            BindSymbols(api, h, name);
            loaded = true;
            return api;
        }
#ifdef _WIN32
        // A library that is there but doesn't load (a 32-bit fbclient.dll in
        // a 64-bit process, a missing dependency) says why; "not found"
        // stays implicit. A missing dependency is also ERROR_MOD_NOT_FOUND,
        // so a path candidate is checked on disk.
        DWORD err = GetLastError();
        bool there = name.find_first_of("\\/") != std::string::npos
                         ? GetFileAttributesA(name.c_str()) != INVALID_FILE_ATTRIBUTES
                         : (err != ERROR_MOD_NOT_FOUND && err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND);
        if (there) {
            std::string why = PlatformOpenError();
            while (!why.empty() && (why.back() == '\n' || why.back() == '\r' || why.back() == ' ')) {
                why.pop_back();
            }
            tried.push_back(name + " (error " + std::to_string(err) + ": " + why + ")");
            continue;
        }
#endif
        tried.push_back(name);
    }

    std::string msg =
        "Firebird client library not found. Install the Firebird client "
        "(libfbclient on Linux/macOS, fbclient.dll on Windows) or set "
        "DUCKDB_FIREBIRD_CLIENT_LIBRARY=/path/to/library. Tried: ";
    bool first = true;
    for (const auto &name : tried) {
        if (!first) msg += ", ";
        msg += name;
        first = false;
    }
    throw IOException(msg);
}

} // namespace duckdb
