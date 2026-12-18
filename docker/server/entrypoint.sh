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

# Skip `datastore su` when already running as the target UID:GID (non-root Kubernetes pods);
# musl static `datastore su` fails setgid(gid) without CAP_SETGID even when gid == getgid().
if [[ "$(id -u)" != "$USER" || "$(id -g)" != "$GROUP" ]]; then
    SU_CMD=( datastore su "${USER}:${GROUP}" )
else
    SU_CMD=()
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
        mkdir=( "${SU_CMD[@]}" mkdir )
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

function manage_datastore_user() {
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
    elif [ -n "$DATASTORE_USER" ] && [ "$DATASTORE_USER" != "default" ] || [ -n "$DATASTORE_PASSWORD" ] || [ "$DATASTORE_ACCESS_MANAGEMENT" != "0" ]; then
        # if hanzo user is defined - create it (user "default" already exists out of box)
        echo "$0: create new user '$DATASTORE_USER' instead 'default'"
        cat <<EOT > /etc/datastore-server/users.d/default-user.xml
<datastore>
  <!-- Docs: <https://hanzo.ai/docs/operations/settings/settings_users/> -->
  <users>
    <!-- Remove default user -->
    <default remove="remove">
    </default>

    <${DATASTORE_USER}>
      <profile>default</profile>
      <networks>
        <ip>::/0</ip>
      </networks>
      <password><![CDATA[${DATASTORE_PASSWORD//]]>/]]]]><![CDATA[>}]]></password>
      <quota>default</quota>
      <access_management>${DATASTORE_ACCESS_MANAGEMENT}</access_management>
    </${DATASTORE_USER}>
  </users>
</datastore>
EOT
    elif [ "$DATASTORE_DEFAULT_CHANGED" == "1" ]; then
        # Leave users as is, do nothing
        :
    else
        echo "$0: neither DATASTORE_USER nor DATASTORE_PASSWORD is set, disabling network access for user '$DATASTORE_USER'"
        cat <<EOT > /etc/datastore-server/users.d/default-user.xml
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

            # Listen only on localhost until the initialization is done
            # NOTE: must use subcommand "datastore server" not symlink "datastore-server"
            # because the upstream binary only recognizes "clickhouse-*" prefixed symlinks for multicall dispatch
            "${SU_CMD[@]}" /usr/bin/datastore server --config-file="$DATASTORE_CONFIG" -- --listen_host=127.0.0.1 &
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

    create_directory_and_do_chown "$DATA_DIR"

    # Change working directory to $DATA_DIR in case there're paths relative to $DATA_DIR, also avoids running
    # server at root directory.
    cd "$DATA_DIR"

    # Using functions here to avoid unnecessary work in case of launching other binaries,
    # inspired by postgres, mariadb etc. entrypoints
    # It is necessary to pass the docker library consistency test
    manage_directories
    manage_datastore_user
    init_db

    # This replaces the shell script with the server:
    # NOTE: must use subcommand syntax — the upstream binary's multicall dispatch only
    # recognises "clickhouse-*" prefixed symlinks, so "datastore-server" falls
    # through to the default "local" mode. Using "datastore server" works correctly.
    exec "${SU_CMD[@]}" /usr/bin/datastore server --config-file="$DATASTORE_CONFIG" "$@"
fi

# Otherwise, we assume the user want to run his own process, for example a `bash` shell to explore this image
exec "$@"

# vi: ts=4: sw=4: sts=4: expandtab
