#!/bin/bash

set -eo pipefail
shopt -s nullglob

DO_CHOWN=1
if [[ "${DATASTORE_RUN_AS_ROOT:=0}" = "1" || "${DATASTORE_DO_NOT_CHOWN:-0}" = "1" ]]; then
    DO_CHOWN=0
fi

# support `docker run --user=xxx:xxxx`
if [[ "$(id -u)" = "0" ]]; then
    if [[ "$DATASTORE_RUN_AS_ROOT" = 1 ]]; then
        USER=0
        GROUP=0
    else
        USER="${DATASTORE_UID:-"$(id -u datastore)"}"
        GROUP="${DATASTORE_GID:-"$(id -g datastore)"}"
    fi
else
    USER="$(id -u)"
    GROUP="$(id -g)"
    DO_CHOWN=0
fi

# set some vars
DATASTORE_CONFIG="${DATASTORE_CONFIG:-/etc/datastore-server/config.xml}"

# get directories locations
DATA_DIR="$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key=path || true)"
TMP_DIR="$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key=tmp_path || true)"
USER_PATH="$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key=user_files_path || true)"
LOG_PATH="$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key=logger.log || true)"
LOG_DIR=""
if [ -n "$LOG_PATH" ]; then LOG_DIR="$(dirname "$LOG_PATH")"; fi
ERROR_LOG_PATH="$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key=logger.errorlog || true)"
ERROR_LOG_DIR=""
if [ -n "$ERROR_LOG_PATH" ]; then ERROR_LOG_DIR="$(dirname "$ERROR_LOG_PATH")"; fi
FORMAT_SCHEMA_PATH="$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key=format_schema_path || true)"

# There could be many disks declared in config
readarray -t DISKS_PATHS < <(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key='storage_configuration.disks.*.path' || true)
readarray -t DISKS_METADATA_PATHS < <(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key='storage_configuration.disks.*.metadata_path' || true)

# A `filesystem_caches` entry is not a `storage_configuration` disk, so the paths above do not cover
# it, and `FileCache::initialize` cannot create one under a directory the server does not own.
# Absolute entries only: those are used verbatim, while a relative one is resolved by the server
# against a prefix (`filesystem_caches_path`, or `<path>/caches` when unset) that this script cannot
# reconstruct, so preparing it as written would create a directory nothing opens.
readarray -t FILESYSTEM_CACHES_PATHS < <(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key='filesystem_caches.*.path' | grep '^/' || true)

DATASTORE_USER="${DATASTORE_USER:-default}"
DATASTORE_PASSWORD_FILE="${DATASTORE_PASSWORD_FILE:-}"
if [[ -n "${DATASTORE_PASSWORD_FILE}" && -f "${DATASTORE_PASSWORD_FILE}" ]]; then
    DATASTORE_PASSWORD="$(cat "${DATASTORE_PASSWORD_FILE}")"
fi
DATASTORE_PASSWORD="${DATASTORE_PASSWORD:-}"
DATASTORE_DB="${DATASTORE_DB:-}"
DATASTORE_ACCESS_MANAGEMENT="${DATASTORE_DEFAULT_ACCESS_MANAGEMENT:-0}"
DATASTORE_SKIP_USER_SETUP="${DATASTORE_SKIP_USER_SETUP:-0}"

function create_directory_and_do_chown() {
    local dir=$1
    # check if variable not empty
    [ -z "$dir" ] && return
    # ensure directories exist
    if [ "$DO_CHOWN" = "1" ]; then
        mkdir=( mkdir )
    else
        # if DO_CHOWN=0 it means that the system does not map root user to "admin" permissions
        # it mainly happens on NFS mounts where root==nobody for security reasons
        # thus mkdir MUST run with user id/gid and not from nobody that has zero permissions
        mkdir=( datastore su "${USER}:${GROUP}" mkdir )
    fi
    if ! "${mkdir[@]}" -p "$dir"; then
        echo "Couldn't create necessary directory: $dir"
        exit 1
    fi

    if [ "$DO_CHOWN" = "1" ]; then
        # ensure proper directories permissions
        # but skip it for if directory already has proper premissions, cause recursive chown may be slow
        if [ "$(stat -c %u "$dir")" != "$USER" ] || [ "$(stat -c %g "$dir")" != "$GROUP" ]; then
            chown -R "$USER:$GROUP" "$dir"
        fi
    fi
}

function manage_directories() {
    for dir in "$ERROR_LOG_DIR" \
      "$LOG_DIR" \
      "$TMP_DIR" \
      "$USER_PATH" \
      "$FORMAT_SCHEMA_PATH" \
      "${DISKS_PATHS[@]}" \
      "${DISKS_METADATA_PATHS[@]}" \
      "${FILESYSTEM_CACHES_PATHS[@]}"
    do
        create_directory_and_do_chown "$dir"
    done
}

# Whether the server accepts connections from other hosts: only if the access is protected, see `manage_user`.
# The wildcard addresses of `docker_related_config.xml` are taken from the variables exported for the final server
# when it is set. Without them, the server listens only on the loopback interface.
DATASTORE_LISTEN_ALL=0

# Writes the standard input to the file of the user set up by this script.
function write_default_user_xml() {
    if ! cat > /etc/datastore-server/users.d/default-user.xml; then
        # Starting without this file would leave the shipped `default` user without the requested password or network restriction.
        echo >&2 "$0: error: cannot write /etc/datastore-server/users.d/default-user.xml;" \
            "set DATASTORE_SKIP_USER_SETUP=1 to manage the users yourself"
        exit 1
    fi
}

# Whether the server lets the user with the given name in with an empty password. The answer is in
# `DATASTORE_USER_HAS_NO_PASSWORD`, and it is the one of the server itself: `datastore extract-from-config` loads the
# users configuration as the server does (the encrypted elements decrypted), reads the authentication methods of the
# user with the parser of the server (the fields of the user, or the elements of `auth_methods`, any of which lets
# the user in) and asks its check of the credentials. So `no_password`, an empty `password` (as in the configuration
# shipped in the image) and the hash of an empty password are no password (1), and a user that also needs a one-time
# password is protected (0), as a user that does not exist: it has nothing to protect.
# The answer is empty if the user cannot be read: the server would not load it either, or its authentication is in
# ZooKeeper, which is not read here. The error is printed by `datastore extract-from-config`.
function check_user_password() {
    DATASTORE_USER_HAS_NO_PASSWORD=$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --user-accepts-empty-password "$1") \
        || DATASTORE_USER_HAS_NO_PASSWORD=
}

function manage_user() {
    # A password file that cannot be read must not become an empty password.
    if [[ -n "$DATASTORE_PASSWORD_FILE" && ! ( -f "$DATASTORE_PASSWORD_FILE" && -r "$DATASTORE_PASSWORD_FILE" ) ]]; then
        echo >&2 "$0: error: cannot read DATASTORE_PASSWORD_FILE '$DATASTORE_PASSWORD_FILE'"
        exit 1
    fi

    # Check if the `default` user is changed through any mounted file. It will mean that user took care of it already
    # First, extract the users_xml.path and check it's relative or absolute
    local USERS_XML USERS_CONFIG
    USERS_XML=$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key='user_directories.users_xml.path')
    case $USERS_XML in
        /* ) # absolute path
            cp "$USERS_XML" /tmp
            USERS_CONFIG="/tmp/$(basename "$USERS_XML")"
            ;;
        * ) # relative path to the $DATASTORE_CONFIG
            cp "$(dirname "$DATASTORE_CONFIG")/${USERS_XML}" /tmp
            USERS_CONFIG="/tmp/$(basename "$USERS_XML")"
            ;;
    esac

    # Compare original `users.default` to the processed one
    local ORIGINAL_DEFAULT PROCESSED_DEFAULT DATASTORE_DEFAULT_CHANGED
    ORIGINAL_DEFAULT=$(datastore extract-from-config --config-file "$USERS_CONFIG" --key='users.default' | sha256sum)
    PROCESSED_DEFAULT=$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --users --key='users.default' --try | sha256sum)
    [ "$ORIGINAL_DEFAULT" == "$PROCESSED_DEFAULT" ] && DATASTORE_DEFAULT_CHANGED=0 || DATASTORE_DEFAULT_CHANGED=1

    if [ "$DATASTORE_SKIP_USER_SETUP" == "1" ]; then
        echo "$0: explicitly skip changing user 'default'"
        echo "$0: the users are managed by your configuration, and the server listens on all interfaces:" \
            "make sure that no user can connect from other hosts without a password"
        DATASTORE_LISTEN_ALL=1
        return
    elif [ -n "$DATASTORE_USER" ] && [ "$DATASTORE_USER" != "default" ] || [ -n "$DATASTORE_PASSWORD" ] || [ "$DATASTORE_ACCESS_MANAGEMENT" != "0" ]; then
        # if hanzo user is defined - create it (user "default" already exists out of box)
        echo "$0: create new user '$DATASTORE_USER' instead 'default'"
        # A user without a password is not available from other hosts, the same as `default` when nothing is set.
        local DATASTORE_USER_NETWORKS='<ip>::/0</ip>'
        if [ -z "$DATASTORE_PASSWORD" ]; then
            DATASTORE_USER_NETWORKS='<ip>::1</ip>
        <ip>127.0.0.1</ip>'
        fi
        write_default_user_xml <<EOT
<datastore>
  <!-- Docs: <https://hanzo.ai/docs/operations/settings/settings_users/> -->
  <users>
    <!-- Remove default user -->
    <default remove="remove">
    </default>

    <${DATASTORE_USER}>
      <profile>default</profile>
      <networks>
        ${DATASTORE_USER_NETWORKS}
      </networks>
      <password><![CDATA[${DATASTORE_PASSWORD//]]>/]]]]><![CDATA[>}]]></password>
      <quota>default</quota>
      <access_management>${DATASTORE_ACCESS_MANAGEMENT}</access_management>
    </${DATASTORE_USER}>
  </users>
</datastore>
EOT
        if [ -z "$DATASTORE_PASSWORD" ]; then
            echo "$0: DATASTORE_PASSWORD is not set: user '$DATASTORE_USER' can connect only from localhost," \
                "and the server listens only on localhost. Set DATASTORE_PASSWORD to accept connections from other hosts"
            return
        fi
    elif [ "$DATASTORE_DEFAULT_CHANGED" == "1" ]; then
        # Leave users as is, do nothing
        :
    else
        echo "$0: neither DATASTORE_USER nor DATASTORE_PASSWORD is set, disabling network access for user '$DATASTORE_USER'"
        write_default_user_xml <<EOT
<datastore>
  <!-- Docs: <https://hanzo.ai/docs/operations/settings/settings_users/> -->
  <users>
    <default>
      <!-- User default is available only locally -->
      <networks>
        <ip>::1</ip>
        <ip>127.0.0.1</ip>
      </networks>
    </default>
  </users>
</datastore>
EOT
    fi

    # The server accepts connections from other hosts only if `default` has a password after the setup above, with the
    # mounted files merged, or does not exist. It is checked in the configuration as the server reads it, not assumed
    # from the environment: a mounted file can define `default` again, after the user written above.
    # The server arguments can select another configuration file (`-- --config-file=...`) or other users files
    # (`-- --user_directories.users_xml.path=...`, `-- --users_config=...`), and this script does not read the
    # configuration with them: the users checked here are then not the ones of the server.
    # The server takes a property from an argument with any number of leading dashes, and its value from the same
    # argument after `=` or from the next one.
    local ARG ARG_KEY
    for ARG in "$@"; do
        ARG_KEY="${ARG#"${ARG%%[!-]*}"}"
        ARG_KEY="${ARG_KEY%%=*}"
        if [[ "$ARG" == -* ]] && [[ "$ARG_KEY" == config-file || "$ARG_KEY" == users_config || "$ARG_KEY" == user_directories* ]]; then
            echo "$0: the server arguments select the configuration file or the users files ($ARG_KEY)," \
                "so the users of the server cannot be checked: the server listens only on localhost." \
                "Select them with the DATASTORE_CONFIG environment variable and in the configuration files instead," \
                "or set DATASTORE_SKIP_USER_SETUP=1 if your configuration protects the users"
            return
        fi
    done
    # Only the users file of the `users_xml` storage is checked below, the one where the user is written above.
    # The server loads the users of every users file: the one of `users_config` and the ones of the other storages of
    # this type in `user_directories`. A user `default` without a password there is not seen here.
    local OTHER_USERS_CONFIG USERS_STORAGES USERS_STORAGE USERS_FILES=0
    OTHER_USERS_CONFIG=$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key='users_config' --try)
    if [ -n "$OTHER_USERS_CONFIG" ] && [ "$OTHER_USERS_CONFIG" != "$USERS_XML" ]; then
        USERS_FILES=1
    fi
    USERS_STORAGES=$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key='user_directories' --subkeys)
    readarray -t USERS_STORAGES <<< "$USERS_STORAGES"
    for USERS_STORAGE in "${USERS_STORAGES[@]}"; do
        # A repeated storage is listed with its index: `users_xml[1]`.
        case "${USERS_STORAGE%%\[*}" in
            users_xml | users.xml | users_config ) USERS_FILES=$((USERS_FILES + 1)) ;;
        esac
    done
    if [ "$USERS_FILES" != "1" ]; then
        echo "$0: the configuration has several users files, and only the one of user_directories.users_xml is checked:" \
            "the server listens only on localhost. Set DATASTORE_SKIP_USER_SETUP=1 if your configuration protects the users"
        return
    fi
    # The same holds for the user requested with DATASTORE_USER: a mounted file can define it again as well.
    local CHECKED_USERS=(default) CHECKED_USER
    if [ "$DATASTORE_USER" != "default" ]; then
        CHECKED_USERS+=("$DATASTORE_USER")
    fi
    for CHECKED_USER in "${CHECKED_USERS[@]}"; do
        check_user_password "$CHECKED_USER"
        # Only the answer that the user is protected, for every user, opens the server to other hosts.
        if [ "$DATASTORE_USER_HAS_NO_PASSWORD" == "1" ] && [ -n "$DATASTORE_PASSWORD" ]; then
            echo "$0: user '$CHECKED_USER' has no password, although DATASTORE_PASSWORD is set: the configuration overrides" \
                "or does not use the user written to /etc/datastore-server/users.d/default-user.xml." \
                "The server listens only on localhost"
            return
        elif [ "$DATASTORE_USER_HAS_NO_PASSWORD" == "1" ]; then
            echo "$0: user '$CHECKED_USER' has no password: the server listens only on localhost." \
                "Set DATASTORE_PASSWORD to accept connections from other hosts," \
                "or DATASTORE_SKIP_USER_SETUP=1 if your configuration protects the users"
            return
        elif [ "$DATASTORE_USER_HAS_NO_PASSWORD" != "0" ]; then
            echo "$0: user '$CHECKED_USER' cannot be checked, see the error above: the server listens only on localhost." \
                "Set DATASTORE_SKIP_USER_SETUP=1 if your configuration protects the users"
            return
        fi
    done
    DATASTORE_LISTEN_ALL=1
}

DATASTORE_ALWAYS_RUN_INITDB_SCRIPTS="${DATASTORE_ALWAYS_RUN_INITDB_SCRIPTS:-}"

function init_db() {
    # checking $DATA_DIR for initialization
    if [ -d "${DATA_DIR%/}/data" ]; then
        DATABASE_ALREADY_EXISTS='true'
    fi

    # run initialization if flag DATASTORE_ALWAYS_RUN_INITDB_SCRIPTS is not empty or data directory is empty
    if [[ -n "${DATASTORE_ALWAYS_RUN_INITDB_SCRIPTS}" || -z "${DATABASE_ALREADY_EXISTS}" ]]; then
      RUN_INITDB_SCRIPTS='true'
    fi

    if [ -n "${RUN_INITDB_SCRIPTS}" ]; then
        if [ -n "$(ls /docker-entrypoint-initdb.d/)" ] || [ -n "$DATASTORE_DB" ]; then
            # port is needed to check if server is ready for connections
            HTTP_PORT="$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key=http_port --try)"
            HTTPS_PORT="$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key=https_port --try)"
            NATIVE_PORT="$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key=tcp_port --try)"

            if [ -n "$HTTP_PORT" ]; then
                URL="http://127.0.0.1:$HTTP_PORT/ping"
            else
                URL="https://127.0.0.1:$HTTPS_PORT/ping"
            fi

            # Listen only on localhost until the initialization is done.
            # A `listen_host` from the command line replaces only the entry of the configuration files with the same key
            # (`listen_host`, `listen_host[1]`, ...), and the others stay. So every entry of the configuration files is
            # replaced, each with its own loopback address (every address of 127.0.0.0/8 is one): the same address twice
            # would fail to bind.
            local LISTEN_ARGS=() LISTEN_NAME LISTEN_INDEX
            for LISTEN_NAME in listen_host interserver_listen_host; do
                LISTEN_ARGS+=("--${LISTEN_NAME}=127.0.0.1")
                LISTEN_INDEX=1
                # Without `--try`, a missing key is an error, and an entry with an empty value (it is the wildcard address) is not.
                while datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key="${LISTEN_NAME}[$LISTEN_INDEX]" > /dev/null 2>&1; do
                    LISTEN_ARGS+=("--${LISTEN_NAME}[$LISTEN_INDEX]=127.0.0.$((LISTEN_INDEX + 1))")
                    LISTEN_INDEX=$((LISTEN_INDEX + 1))
                done
                # The loop ends at a failure to read the configuration as well. With `--try`, a missing key is not an error,
                # so this stops the script (`set -e`) instead of starting a server with entries that are not replaced.
                datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key="${LISTEN_NAME}[$LISTEN_INDEX]" --try > /dev/null
            done
            # The streaming exchange of distributed queries has its own `streaming_exchange_listen_host`, not `listen_host`:
            # no listener for it during the initialization (port 0 disables it).
            LISTEN_ARGS+=("--distributed_query.streaming_exchange_port=0")
            # A protocol with its own `host` does not use `listen_host`, e.g. `<protocols><bootstrap><host>0.0.0.0</host>...`
            # in a mounted configuration file: every protocol gets `127.0.0.1` as its host. A protocol without a port opens
            # no listener, so the host does not affect it. A failure to read the configuration stops the script (`set -e`).
            local PROTOCOLS PROTOCOL
            PROTOCOLS=$(datastore extract-from-config --config-file "$DATASTORE_CONFIG" --key='protocols' --subkeys)
            readarray -t PROTOCOLS <<< "$PROTOCOLS"
            for PROTOCOL in "${PROTOCOLS[@]}"; do
                if [ -n "$PROTOCOL" ]; then
                    LISTEN_ARGS+=("--protocols.${PROTOCOL}.host=127.0.0.1")
                fi
            done
            # NOTE: must use subcommand "datastore server" not symlink "datastore-server"
            # because the upstream binary only recognizes "clickhouse-*" prefixed symlinks for multicall dispatch
            datastore su "${USER}:${GROUP}" /usr/bin/datastore server --config-file="$DATASTORE_CONFIG" -- "${LISTEN_ARGS[@]}" &
            pid="$!"

            # check if server is ready to accept connections
            # will try to send ping via http_port (max 1000 retries by default, with 1 sec timeout and 1 sec delay between retries)
            tries=${DATASTORE_INIT_TIMEOUT:-1000}
            while ! wget --spider --no-check-certificate -T 1 -q "$URL" 2>/dev/null; do
                if [ "$tries" -le "0" ]; then
                    echo >&2 'Hanzo Datastore init process timeout.'
                    exit 1
                fi
                tries=$(( tries-1 ))
                sleep 1
            done

            hanzoclient=( datastore-client --multiquery --host "127.0.0.1" --port "$NATIVE_PORT" -u "$DATASTORE_USER" --password "$DATASTORE_PASSWORD" )

            echo

            # create default database, if defined
            if [ -n "$DATASTORE_DB" ]; then
                echo "$0: create database '$DATASTORE_DB'"
                "${hanzoclient[@]}" -q "CREATE DATABASE IF NOT EXISTS $DATASTORE_DB";
            fi

            for f in /docker-entrypoint-initdb.d/*; do
                case "$f" in
                    *.sh)
                        if [ -x "$f" ]; then
                            echo "$0: running $f"
                            "$f"
                        else
                            echo "$0: sourcing $f"
                            # shellcheck source=/dev/null
                            . "$f"
                        fi
                        ;;
                    *.sql)    echo "$0: running $f"; "${hanzoclient[@]}" < "$f" ; echo ;;
                    *.sql.gz) echo "$0: running $f"; gunzip -c "$f" | "${hanzoclient[@]}"; echo ;;
                    *)        echo "$0: ignoring $f" ;;
                esac
                echo
            done

            if ! kill -s TERM "$pid" || ! wait "$pid"; then
                echo >&2 'Finishing of Hanzo Datastore init process failed.'
                exit 1
            fi
        fi
    else
        echo "Hanzo Datastore directory appears to contain a database; Skipping initialization"
    fi
}

# The server adjusts some of its resource limits by itself, but it runs as an unprivileged user, which can only raise
# a soft limit up to the hard one. Raising a hard limit requires the `SYS_RESOURCE` capability (e.g. `docker run
# --cap-add=SYS_RESOURCE`), and the server does not have it after the switch of the user, even if the container does.
# The limits are inherited, so they are raised here, as far as this process is permitted to: without the capability
# the hard limits stay as they are.
function raise_resource_limits() {
    # Pending signals (`ulimit -i`). The query profiler keeps a couple of timers for every thread of the server, and
    # every timer takes a slot in the queue of pending signals of the user, which is shared by all the processes of
    # the user on the host, including the ones in other containers. When the queue is full, the server cannot create
    # the timers: it logs `CANNOT_CREATE_TIMER` and does not profile the affected threads. The server raises this
    # limit only if `pending_signals` is configured, so the soft limit is raised here as well.
    if ! ulimit -i unlimited 2> /dev/null; then
        local soft hard
        soft="$(ulimit -S -i)"
        hard="$(ulimit -H -i)"
        if [ "$soft" != "$hard" ]; then
            # The profiler is optional: the server starts even if a sandbox does not let it change the limit.
            ulimit -S -i "$hard" || true
        fi
    fi

    # Threads (`ulimit -u`), counted for the user on the whole host as well. The server raises the soft limit up to
    # the hard one and warns if it is lower than 30000.
    ulimit -u unlimited 2> /dev/null || true

    # The size of a core dump (`ulimit -c`). The server sets the soft limit to `core_dump.size_limit`, so only the
    # hard one is lifted.
    ulimit -H -c unlimited 2> /dev/null || true

    # Open files (`ulimit -n`). The server raises the soft limit to `max_open_files`, or up to the hard limit if it
    # is not set. So the hard limit is lifted only if `max_open_files` is set, in the configuration file or in the
    # arguments of the server, and it is lifted up to the system maximum: the value is for the server to parse
    # (e.g. `100K`). Without `max_open_files` the server would raise its soft limit up to that maximum as well, and
    # the maximum can be two billion.
    #
    # The server takes a property from an argument with any number of leading dashes, as `--key=value` or
    # `--key value`, and the last one wins. This way the arguments can also choose another configuration file
    # (`-- --config-file=/etc/datastore-server/custom.xml`), and then it is the one to look into.
    local config_file="$DATASTORE_CONFIG" max_open_files="" arg previous=""
    for arg in "$@"; do
        if [[ "$arg" =~ ^-+config-file=(.*)$ ]]; then
            config_file="${BASH_REMATCH[1]}"
        elif [[ "$previous" =~ ^-+config-file$ && "$arg" != -* && "$arg" != *=* ]]; then
            config_file="$arg"
        elif [[ "$arg" =~ ^-+max_open_files(=|$) ]]; then
            max_open_files="$arg"
        fi
        previous="$arg"
    done
    if [ -z "$max_open_files" ]; then
        max_open_files="$(datastore extract-from-config --config-file "$config_file" --key=max_open_files --try || true)"
    fi
    if [ -n "$max_open_files" ] && [ -r /proc/sys/fs/nr_open ]; then
        ulimit -H -n "$(< /proc/sys/fs/nr_open)" 2> /dev/null || true
    fi
}

# if no args passed to `docker run` or first argument start with `--`, then the user is passing datastore-server arguments
if [[ $# -lt 1 ]] || [[ "$1" == "--"* ]]; then
    # Watchdog is launched by default, but does not send SIGINT to the main process,
    # so the container can't be finished by ctrl+c
    DATASTORE_WATCHDOG_ENABLE=${DATASTORE_WATCHDOG_ENABLE:-0}
    export DATASTORE_WATCHDOG_ENABLE

    # First of all: everything started below inherits the limits, including the temporary server of the initialization.
    raise_resource_limits "$@"

    # Only this script decides whether the server listens on the wildcard addresses (see `docker_related_config.xml`),
    # and the temporary server of the initialization never does.
    unset DATASTORE_DOCKER_LISTEN_HOST_IPV6 DATASTORE_DOCKER_LISTEN_HOST_IPV4

    create_directory_and_do_chown "$DATA_DIR"

    # Change working directory to $DATA_DIR in case there're paths relative to $DATA_DIR, also avoids running
    # server at root directory.
    cd "$DATA_DIR"

    # Using functions here to avoid unnecessary work in case of launching other binaries,
    # inspired by postgres, mariadb etc. entrypoints
    # It is necessary to pass the docker library consistency test
    manage_directories
    manage_user "$@"
    init_db

    if [ "$DATASTORE_LISTEN_ALL" == "1" ]; then
        export DATASTORE_DOCKER_LISTEN_HOST_IPV6='::'
        export DATASTORE_DOCKER_LISTEN_HOST_IPV4='0.0.0.0'
    fi

    # This replaces the shell script with the server:
    # NOTE: must use subcommand syntax — the upstream binary's multicall dispatch only
    # recognises "clickhouse-*" prefixed symlinks, so "datastore-server" falls
    # through to the default "local" mode. Using "datastore server" works correctly.
    exec datastore su "${USER}:${GROUP}" /usr/bin/datastore server --config-file="$DATASTORE_CONFIG" "$@"
fi

# Otherwise, we assume the user want to run his own process, for example a `bash` shell to explore this image
exec "$@"

# vi: ts=4: sw=4: sts=4: expandtab
