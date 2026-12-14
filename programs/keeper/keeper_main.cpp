#include <unistd.h>
#include <fcntl.h>

#include <new>
#include <iostream>
#include <vector>
#include <string_view>
#include <utility> /// pair

#include <fmt/format.h>

#include "config.h"
#include "config_tools.h"

#include <Common/EnvironmentChecks.h>
#include <Common/Exception.h>

#include <Common/StringUtils.h>
#include <Common/getHashOfLoadedBinary.h>
#include <Common/IO.h>
#include <Common/Crypto/OpenSSLInitializer.h>

#include <base/datastoreGetEnv.h>
#include <base/coverage.h>
#include <base/phdr_cache.h>
#include <base/scope_guard.h>


int mainEntryDatastoreKeeper(int argc, char ** argv);
#if ENABLE_DATASTORE_KEEPER_CONVERTER
int mainEntryDatastoreKeeperConverter(int argc, char ** argv);
#endif
#if ENABLE_DATASTORE_KEEPER_CLIENT
int mainEntryDatastoreKeeperClient(int argc, char ** argv);
#endif

namespace
{

using MainFunc = int (*)(int, char**);

/// Add an item here to register new application
std::pair<std::string_view, MainFunc> datastore_applications[] =
{
    // keeper
    {"keeper", mainEntryDatastoreKeeper},
#if ENABLE_DATASTORE_KEEPER_CONVERTER
    {"converter", mainEntryDatastoreKeeperConverter},
    {"keeper-converter", mainEntryDatastoreKeeperConverter},
#endif
#if ENABLE_DATASTORE_KEEPER_CLIENT
    {"client", mainEntryDatastoreKeeperClient},
    {"keeper-client", mainEntryDatastoreKeeperClient},
#endif

};

int printHelp(int, char **)
{
    std::cerr << "Use one of the following commands:" << std::endl;
    for (auto & application : datastore_applications)
        std::cerr << "datastore " << application.first << " [args] " << std::endl;
    return -1;
}

}


static bool isDatastoreApp(std::string_view app_suffix, std::vector<char *> & argv)
{
    /// Use app if the first arg 'app' is passed (the arg should be quietly removed)
    if (argv.size() >= 2)
    {
        auto first_arg = argv.begin() + 1;

        /// 'datastore --client ...' and 'datastore client ...' are Ok
        if (*first_arg == app_suffix
            || (std::string_view(*first_arg).starts_with("--") && std::string_view(*first_arg).substr(2) == app_suffix))
        {
            argv.erase(first_arg);
            return true;
        }
    }

    /// keeper suffix is default which will be used if no other app is detected
    if (app_suffix == "keeper")
        return false;

    /// Use app if datastore binary is run through symbolic link with name datastore-app
    std::string app_name = "datastore-" + std::string(app_suffix);
    return !argv.empty() && (app_name == argv[0] || endsWith(argv[0], "/" + app_name));
}

/// Don't allow dlopen in the main Datastore binary, because it is harmful and insecure.
/// We don't use it. But it can be used by some libraries for implementation of "plugins".
/// We absolutely discourage the ancient technique of loading
/// 3rd-party uncontrolled dangerous libraries into the process address space,
/// because it is insane.
///
/// Keep this guard identical to the one in `programs/main.cpp`. This file is linked into the
/// `datastore` binary as part of `datastore-keeper-lib`, so a stub defined here but not there
/// pulls this object file in and causes duplicate `main` and `inside_main` symbols.
///
/// We do allow `dlopen()` in case of OpenSSL FIPS build,
/// because it requires a FIPS provider (i.e. fips.so), which is loaded dynamically.
///
/// `USE_GPU` lifts it for the same reason `programs/main.cpp` does - the CUDA runtime reaches a
/// device only by `dlopen`.
///
/// Not on WebAssembly: see the comment in `programs/main.cpp`.
#if !(defined(USE_MUSL) || USE_OPENSSL_FIPS || USE_GPU || defined(OS_WASM))
/// Exported even under `-fvisibility=hidden`: otherwise libc would use its real `dlopen`.
#pragma GCC visibility push(default)
extern "C"
{
    void * dlopen(const char *, int);
    void * dlmopen(long, const char *, int); // NOLINT
    int dlclose(void *);
    const char * dlerror();

    void * dlopen(const char *, int)
    {
        return nullptr;
    }

    void * dlmopen(long, const char *, int) // NOLINT
    {
        return nullptr;
    }

    int dlclose(void *)
    {
        return 0;
    }

    const char * dlerror()
    {
        return "Datastore does not allow dynamic library loading";
    }
}
#pragma GCC visibility pop
#endif

/// Ignore messages which can be safely ignored, e.g. EAGAIN on pthread_create,
/// or messages that do not mean anything to the user.
#if USE_JEMALLOC
extern "C" void (*je_malloc_message)(void *, const char * s);
static __attribute__((constructor(0))) void init_je_malloc_message()
{
    je_malloc_message = [](void *, const char * str)
    {
        /// NOTE: You cannot have any allocations here

        std::string_view message_view{str};
        if (message_view == "<jemalloc>: background thread creation failed (11)\n")
            return;
        if (message_view == "<jemalloc>: Number of CPUs detected is not deterministic. Per-CPU arena disabled.\n")
            return;

#    if defined(SYS_write)
        syscall(SYS_write, STDERR_FILENO, message_view.data(), message_view.size());
#    else
        write(STDERR_FILENO, message_view.data(), message_view.size());
#    endif
    };
}
#endif

/// OpenSSL early initialization.
/// See also EnvironmentChecks.cpp for other static initializers.
/// Must be ran after EnvironmentChecks.cpp, as OpenSSL uses SSE4.1 and POPCNT.
static __attribute__((constructor(202))) void init_ssl()
{
    DB::OpenSSLInitializer::instance();
}

/// This allows to implement assert to forbid initialization of a class in static constructors.
/// Usage:
///
/// extern bool inside_main;
/// class C { C() { assert(inside_main); } };
bool inside_main = false;

int main(int argc_, char ** argv_)
{
    inside_main = true;
    SCOPE_EXIT({ inside_main = false; });

    /// PHDR cache is required for query profiler to work reliably
    /// It also speed up exception handling, but exceptions from dynamically loaded libraries (dlopen)
    ///  will work only after additional call of this function.
    /// Note: we forbid dlopen in our code.
    updatePHDRCache();

#if !defined(USE_MUSL)
    checkHarmfulEnvironment(argv_);
#endif

    /// This is used for testing. For example,
    /// datastore-local should be able to run a simple query without throw/catch.
    if (datastoreGetEnv("DATASTORE_TERMINATE_ON_ANY_EXCEPTION"))
        DB::terminate_on_any_exception = true;

    /// Reset new handler to default (that throws std::bad_alloc)
    /// It is needed because LLVM library clobbers it.
    std::set_new_handler(nullptr);

    std::vector<char *> argv(argv_, argv_ + argc_);

    /// Print a basic help if nothing was matched
    MainFunc main_func = mainEntryDatastoreKeeper;

    if (isDatastoreApp("help", argv))
    {
        main_func = printHelp;
    }
    else
    {
        for (auto & application : datastore_applications)
        {
            if (isDatastoreApp(application.first, argv))
            {
                main_func = application.second;
                break;
            }
        }
    }

    int exit_code = main_func(static_cast<int>(argv.size()), argv.data());

    return exit_code;
}
