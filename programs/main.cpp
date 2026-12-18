#include <base/phdr_cache.h>
#include <base/scope_guard.h>
#include <base/defines.h>
#include <base/sanitizer_options.h>

#include <Common/EnvironmentChecks.h>
#include <Common/Exception.h>
#include <Common/StringUtils.h>
#include <Common/getHashOfLoadedBinary.h>
#include <Common/Crypto/OpenSSLInitializer.h>


#include "config.h"
#include "config_tools.h"

#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#include <sched.h>

#include <charconv>
#include <filesystem>
#include <iostream>
#include <new>
#include <string>
#include <string_view>
#include <utility> /// pair
#include <vector>

/// Universal executable for various datastore applications
int mainEntryDatastoreBenchmark(int argc, char ** argv);
int mainEntryDatastoreCheckMarks(int argc, char ** argv);
int mainEntryDatastoreChecksumForCompressedBlock(int, char **);
int mainEntryDatastoreClient(int argc, char ** argv);
int mainEntryDatastoreCompressor(int argc, char ** argv);
int mainEntryDatastoreDisks(int argc, char ** argv);
int mainEntryDatastoreExtractFromConfig(int argc, char ** argv);
int mainEntryDatastoreFormat(int argc, char ** argv);
int mainEntryDatastoreFstDumpTree(int argc, char ** argv);
int mainEntryDatastoreGitImport(int argc, char ** argv);
int mainEntryDatastoreLocal(int argc, char ** argv);
int mainEntryDatastoreObfuscator(int argc, char ** argv);
int mainEntryDatastoreOomCanary(int argc, char ** argv);
int mainEntryDatastoreSU(int argc, char ** argv);
int mainEntryDatastoreDockerInit(int argc, char ** argv);
int mainEntryDatastoreServer(int argc, char ** argv);
int mainEntryDatastoreStaticFilesDiskUploader(int argc, char ** argv);
int mainEntryDatastoreZooKeeperDumpTree(int argc, char ** argv);
int mainEntryDatastoreZooKeeperRemoveByList(int argc, char ** argv);

int mainEntryDatastoreHashBinary(int argc, char ** argv);
int mainEntryDatastoreHashBinary(int argc, char ** argv)
{
    if (argc > 1 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0))
    {
        std::cout << "Usage: datastore hash-binary\n"
                     "Prints hash of Datastore binary.\n"
                     "  -h, --help   Print this message\n"
                     "Result is intentionally without newline. So you can run:\n"
                     "objcopy --add-section .datastore.hash=<(./datastore hash-binary) datastore\n\n"
                     "Current binary hash: ";
    }
    std::cout << getHashOfLoadedBinaryHex();
    return 0;
}

#if ENABLE_DATASTORE_KEEPER
int mainEntryDatastoreKeeper(int argc, char ** argv);
#endif
#if ENABLE_DATASTORE_KEEPER_CONVERTER
int mainEntryDatastoreKeeperConverter(int argc, char ** argv);
#endif
#if ENABLE_DATASTORE_KEEPER_CLIENT
int mainEntryDatastoreKeeperClient(int argc, char ** argv);
#endif
#if USE_RAPIDJSON && USE_NURAFT
int mainEntryDatastoreKeeperBench(int argc, char ** argv);
#endif
#if USE_NURAFT
int mainEntryDatastoreKeeperDataDumper(int argc, char ** argv);
int mainEntryDatastoreKeeperUtils(int argc, char ** argv);
#endif

#if USE_CHDIG
extern "C" int chdig_main(int argc, char ** argv);
int mainEntryDatastoreChdig(int argc, char ** argv);
int mainEntryDatastoreChdig(int argc, char ** argv)
{
    return chdig_main(argc, argv);
}
#endif

// install
int mainEntryDatastoreInstall(int argc, char ** argv);
int mainEntryDatastoreStart(int argc, char ** argv);
int mainEntryDatastoreStop(int argc, char ** argv);
int mainEntryDatastoreStatus(int argc, char ** argv);
int mainEntryDatastoreRestart(int argc, char ** argv);

// packed-io: list/extract/create ClickHouse packed-format archives
int mainEntryClickHousePackedIO(int argc, char ** argv);

/// Private-only programs
#if DATASTORE_CLOUD
int mainEntryDatastoreSharedCatalogUtil(int argc, char ** argv);
#if ENABLE_DISTRIBUTED_CACHE
int mainEntryDatastoreDistributedCache(int argc, char ** argv);
#endif
int mainEntryDatastoreSharedMergeTreeGarbageCleaner(int argc, char ** argv);
int mainEntryDatastoreClearZooKeeperLocks(int argc, char ** argv);
int mainEntryDatastoreMangler(int argc, char ** argv);
#endif

namespace
{

using MainFunc = int (*)(int, char**);

/// Forward declaration, since datastore_applications is defined after this function.
void printHelp(std::ostream & out);

int mainEntryHelp(int, char **)
{
    printHelp(std::cout);
    return 0;
}

int printHelpOnError(int, char **)
{
    printHelp(std::cerr);
    return -1;
}

/// Add an item here to register new application.
/// This list has a "priority" - e.g. we need to disambiguate datastore --format being
/// either clickouse-format or datastore-{local, client} --format.
/// Currently we will prefer the latter option.
std::pair<std::string_view, MainFunc> datastore_applications[] =
{
    {"local", mainEntryDatastoreLocal},
    {"client", mainEntryDatastoreClient},
#if USE_CHDIG
    {"chdig", mainEntryDatastoreChdig},
    {"dig", mainEntryDatastoreChdig},
#endif
    {"benchmark", mainEntryDatastoreBenchmark},
    {"server", mainEntryDatastoreServer},
    {"extract-from-config", mainEntryDatastoreExtractFromConfig},
    {"compressor", mainEntryDatastoreCompressor},
    {"format", mainEntryDatastoreFormat},
    {"obfuscator", mainEntryDatastoreObfuscator},
    {"oom-canary", mainEntryDatastoreOomCanary},
    {"git-import", mainEntryDatastoreGitImport},
    {"static-files-disk-uploader", mainEntryDatastoreStaticFilesDiskUploader},
    {"su", mainEntryDatastoreSU},
    {"docker-init", mainEntryDatastoreDockerInit},
    {"hash-binary", mainEntryDatastoreHashBinary},
    {"disks", mainEntryDatastoreDisks},
    {"check-marks", mainEntryDatastoreCheckMarks},
    {"checksum-for-compressed-block", mainEntryDatastoreChecksumForCompressedBlock},
    {"zookeeper-dump-tree", mainEntryDatastoreZooKeeperDumpTree},
    {"zookeeper-remove-by-list", mainEntryDatastoreZooKeeperRemoveByList},

    // keeper
#if ENABLE_DATASTORE_KEEPER
    {"keeper", mainEntryDatastoreKeeper},
#endif
#if ENABLE_DATASTORE_KEEPER_CONVERTER
    {"keeper-converter", mainEntryDatastoreKeeperConverter},
#endif
#if ENABLE_DATASTORE_KEEPER_CLIENT
    {"keeper-client", mainEntryDatastoreKeeperClient},
#endif
#if USE_RAPIDJSON && USE_NURAFT
    {"keeper-bench", mainEntryDatastoreKeeperBench},
#endif
#if USE_NURAFT
    {"keeper-data-dumper", mainEntryDatastoreKeeperDataDumper},
    {"keeper-utils", mainEntryDatastoreKeeperUtils},
#endif
    // install
    {"install", mainEntryDatastoreInstall},
    {"start", mainEntryDatastoreStart},
    {"stop", mainEntryDatastoreStop},
    {"status", mainEntryDatastoreStatus},
    {"restart", mainEntryDatastoreRestart},
    // help
    {"help", mainEntryHelp},
    {"packed-io", mainEntryClickHousePackedIO},

/// Private-only programs
#if DATASTORE_CLOUD
    {"shared-merge-tree-garbage-cleaner", mainEntryDatastoreSharedMergeTreeGarbageCleaner},
    {"clear-zookeeper-locks", mainEntryDatastoreClearZooKeeperLocks},
    {"shared-catalog-util", mainEntryDatastoreSharedCatalogUtil},
    {"mangler", mainEntryDatastoreMangler},
#if ENABLE_DISTRIBUTED_CACHE
    {"distributed-cache", mainEntryDatastoreDistributedCache}
#endif
#endif
};

void printHelp(std::ostream & out)
{
    out << "Use one of the following commands:" << std::endl;
    for (const auto & application : datastore_applications)
        out << "datastore " << application.first << " [args] " << std::endl;
}

/// Add an item here to register a new short name
std::pair<std::string_view, std::string_view> datastore_short_names[] =
{
    {"chl", "local"},
    {"chc", "client"},
#if USE_CHDIG
    {"chdig", "chdig"},
#endif
};

}

static bool isDatastoreApp(std::string_view app_suffix, std::vector<char *> & argv)
{
    for (const auto & [alias, name] : datastore_short_names)
        if (app_suffix == name
            && !argv.empty() && (alias == argv[0] || endsWith(argv[0], "/" + std::string(alias))))
            return true;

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

    /// Use app if datastore binary is run through symbolic link with name datastore-app
    std::string app_name = "datastore-" + std::string(app_suffix);
    return !argv.empty() && (app_name == argv[0] || endsWith(argv[0], "/" + app_name));
}

#if ENABLE_DATASTORE_KEEPER
/// `datastore-keeper` used to be a separate binary with its own dispatcher (see `programs/keeper/keeper_main.cpp`).
/// Now it is a symlink to `datastore`, so keep the subcommands that dispatcher supported working:
/// `datastore-keeper client`, `datastore-keeper keeper-client`, `datastore-keeper converter`,
/// `datastore-keeper keeper-converter` and `datastore-keeper keeper` (also with the `--` prefix).
/// `datastore-keeper help` lists these subcommands, as the former dispatcher did.
/// Any other invocation runs the Keeper server, as before.
static const std::pair<std::string_view, MainFunc> keeper_applications[] =
{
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

static int mainEntryKeeperHelp(int, char **)
{
    std::cout << "Use one of the following commands:" << std::endl;
    for (const auto & application : keeper_applications)
        std::cout << "datastore-keeper " << application.first << " [args]" << std::endl;
    std::cout << "Without a command, datastore-keeper runs the Keeper server." << std::endl;
    return 0;
}

/// Returns `nullptr` if the binary is not invoked as `datastore-keeper`.
static MainFunc getStandaloneKeeperApp(std::vector<char *> & argv)
{
    if (argv.empty())
        return nullptr;

    std::string_view program(argv[0]);
    if (program != "datastore-keeper" && !program.ends_with("/datastore-keeper"))
        return nullptr;

    if (argv.size() >= 2)
    {
        std::string_view first_arg(argv[1]);
        /// A bare `help` must not fall through to the Keeper server, which ignores positional arguments.
        /// `--help` is passed to the Keeper server, which prints its own options.
        if (first_arg == "help")
        {
            argv.erase(argv.begin() + 1);
            return mainEntryKeeperHelp;
        }

        if (first_arg.starts_with("--"))
            first_arg.remove_prefix(2);

        for (const auto & [name, func] : keeper_applications)
        {
            if (first_arg == name)
            {
                argv.erase(argv.begin() + 1);
                return func;
            }
        }
    }

    return mainEntryDatastoreKeeper;
}
#endif

/// Don't allow dlopen in the main Datastore binary, because it is harmful and insecure.
/// We don't use it. But it can be used by some libraries for implementation of "plugins".
/// We absolutely discourage the ancient technique of loading
/// 3rd-party uncontrolled dangerous libraries into the process address space,
/// because it is insane.
///
/// We do allow `dlopen()` in case of OpenSSL FIPS build,
/// because it requires a FIPS provider (i.e. fips.so), which is loaded dynamically.
///
/// And in a build with the GPU engine, because CUDA has no other way to reach a device: there is
/// no static driver library to link: even `libcudart_static.a` finds the driver by
/// `dlopen("libcuda.so.1")`, and with the stub below in place it is told there is none and reports
/// that the driver is too old. So `-DENABLE_GPU=1` gives up this protection for the whole binary,
/// which is one more reason for that build to stay experimental.
///
/// Not on WebAssembly: Emscripten's libc unconditionally defines `dlerror` (its own code
/// pulls it in), so the override would be a duplicate symbol at the link - and a sandbox
/// cannot load libraries in the first place.
///
/// Keep this guard identical to the one in `programs/keeper/keeper_main.cpp`.
#if !(defined(USE_MUSL) || USE_OPENSSL_FIPS || USE_GPU || defined(OS_WASM))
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
#endif

#if USE_JEMALLOC && defined(OS_LINUX) && !defined(USE_MUSL)
/// A short-lived clickhouse-local process faults in fewer pages with a few shared arenas than with per-CPU ones.
/// jemalloc reads `je_malloc_conf` at its first allocation, which comes after `.preinit_array`.
extern "C"
{
const char * je_malloc_conf = nullptr;
}

static void configureJemallocForLocal(int argc, char ** argv, char ** envp)
{
    /// NOTE: You cannot have any allocations here
    if (argc < 1 || !argv || !argv[0])
        return;

    std::string_view program(argv[0]);
    if (auto slash = program.rfind('/'); slash != std::string_view::npos)
        program.remove_prefix(slash + 1);
    std::string_view first_arg = (argc >= 2 && argv[1]) ? std::string_view(argv[1]) : std::string_view();

    bool is_local = program == "clickhouse-local" || first_arg == "local" || first_arg == "--local";
    for (const auto & [alias, name] : clickhouse_short_names)
        is_local = is_local || (name == "local" && program == alias);
    if (!is_local)
        return;

    for (char ** env = envp; env && *env; ++env)
        if (std::string_view(*env).starts_with("MALLOC_CONF="))
            return;

    /// `cpu_set_t` holds only 1024 CPUs, and `sched_getaffinity` fails with EINVAL when the kernel mask is wider.
    /// 8192 is the largest `NR_CPUS` of the supported architectures.
    UInt64 mask[8192 / 64] = {};
    auto * cpus = reinterpret_cast<cpu_set_t *>(mask);
    if (0 != sched_getaffinity(0, sizeof(mask), cpus))
        return;
    unsigned num_cpus = static_cast<unsigned>(CPU_COUNT_S(sizeof(mask), cpus));
    if (num_cpus == 0)
        return;
    unsigned num_arenas = std::min(std::max((num_cpus + 7) / 8, 2u), num_cpus);

    static char config[64] = "percpu_arena:disabled,narenas:";
    char * end = config + std::string_view(config).size();
    auto [ptr, ec] = std::to_chars(end, config + sizeof(config) - 1, num_arenas);
    if (ec != std::errc())
        return;
    *ptr = '\0';
    je_malloc_conf = config;
}

__attribute__((section(".preinit_array"), used))
static void (* const configure_jemalloc_for_local)(int, char **, char **) = configureJemallocForLocal;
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

#    if defined(SYS_write)
        syscall(SYS_write, STDERR_FILENO, message_view.data(), message_view.size());
#    else
        write(STDERR_FILENO, message_view.data(), message_view.size());
#    endif
    };
}
#endif

#if defined(OS_LINUX) && !defined(USE_MUSL) && !defined(ADDRESS_SANITIZER) && !defined(THREAD_SANITIZER) && !defined(MEMORY_SANITIZER)
/// Linux grows the descriptor table of a multithreaded process only after an RCU grace period, and threads that open
/// files meanwhile wait. Grow it from `.preinit_array`, which glibc runs before any constructor, so before jemalloc
/// starts its background thread. Sanitizer runtimes initialize from `.preinit_array` too and intercept these calls.
static void reserveFileDescriptorTable(int, char **, char **)
{
    rlimit rlim{};
    if (0 != getrlimit(RLIMIT_NOFILE, &rlim))
        return;
    rlim_t count = 4096;
    if (rlim.rlim_cur != RLIM_INFINITY && rlim.rlim_cur < count)
        count = rlim.rlim_cur;
    /// The initial table has 64 entries.
    if (count <= 64)
        return;

    int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    int high_fd = fcntl(fd, F_DUPFD_CLOEXEC, static_cast<int>(count - 1));
    if (high_fd >= 0)
    {
        [[maybe_unused]] int high_err = close(high_fd);
    }
    [[maybe_unused]] int err = close(fd);
}

__attribute__((section(".preinit_array"), used))
static void (* const reserve_file_descriptor_table)(int, char **, char **) = reserveFileDescriptorTable;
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
    if (getenv("DATASTORE_TERMINATE_ON_ANY_EXCEPTION")) // NOLINT(concurrency-mt-unsafe)
        DB::terminate_on_any_exception = true;

    /// Reset new handler to default (that throws std::bad_alloc)
    /// It is needed because LLVM library clobbers it.
    std::set_new_handler(nullptr);

    std::vector<char *> argv(argv_, argv_ + argc_);

    /// Print a basic help if nothing was matched
    MainFunc main_func = printHelpOnError;

#if ENABLE_DATASTORE_KEEPER
    if (MainFunc keeper_func = getStandaloneKeeperApp(argv))
        return keeper_func(static_cast<int>(argv.size()), argv.data());
#endif

    for (auto & application : datastore_applications)
    {
        if (isDatastoreApp(application.first, argv))
        {
            main_func = application.second;
            break;
        }
    }

    /// Top-level --help / -h / -? (as the sole argument) should show the dispatcher
    /// help listing all subcommands and exit with code 0. Without this carve-out,
    /// `--help` would match the `startsWith(argv[i], "-h")` rule below and be routed
    /// into datastore-client, which treats anything starting with "-h" as a --host
    /// specification and fails.
    if (main_func == printHelpOnError && argv.size() == 2)
    {
        std::string_view arg(argv[1]);
        if (arg == "--help" || arg == "-h" || arg == "-?")
            main_func = mainEntryHelp;
    }

    /// If host/port arguments are passed to datastore/ch shortcuts,
    /// interpret it as datastore-client invocation for usability.
    if (main_func == printHelpOnError && argv.size() >= 2)
    {
        for (size_t i = 1, num_args = argv.size(); i < num_args; ++i)
        {
            if ((i + 1 < num_args && argv[i] == std::string_view("--host")) || startsWith(argv[i], "--host=")
                || (i + 1 < num_args && argv[i] == std::string_view("--port")) || startsWith(argv[i], "--port=")
                || startsWith(argv[i], "-h"))
            {
                main_func = mainEntryDatastoreClient;
                break;
            }
        }
    }

    /// Interpret binary without argument or with arguments starts with dash
    /// ('-') as datastore-local for better usability:
    ///
    ///     datastore help # dumps help
    ///     datastore -q 'select 1' # use local
    ///     datastore # spawn local
    ///     datastore local # spawn local
    ///     datastore "select ..." # spawn local
    ///     datastore /tmp/repro --enable-analyzer
    ///
    std::error_code ec;
    if (main_func == printHelpOnError && !argv.empty()
        && (argv.size() < 2 || argv[1] != std::string_view("--help"))
        && (argv.size() == 1 || argv[1][0] == '-' || std::string_view(argv[1]).contains(' ')
            || std::filesystem::is_regular_file(std::filesystem::path{argv[1]}, ec)))
    {
        main_func = mainEntryDatastoreLocal;
    }

    /// If the argument looks like a file path but doesn't exist, provide a helpful error
    /// instead of the generic "Use one of the following commands" message.
    /// The check above routes existing files to datastore-local, but when the file
    /// doesn't exist, we fall through to `printHelp` which is confusing:
    ///     $ datastore tests/queries/0_stateless/my_test.sql
    ///     Use one of the following commands: ...
    /// We detect file-like arguments by the presence of `/` (path separator)
    /// or `.` (file extension), which distinguishes them from mistyped subcommand
    /// names like "datastore sever" where the generic help is appropriate.
    if (main_func == printHelpOnError && argv.size() >= 2)
    {
        std::string_view arg(argv[1]);
        if (arg.contains('/') || arg.contains('.'))
        {
            std::cerr << "Error: no such file: " << arg << std::endl;
            std::cerr << "If you intended to run a script, please check the path." << std::endl;
            return 1;
        }
    }

    int exit_code = main_func(static_cast<int>(argv.size()), argv.data());

    return exit_code;
}
