#!/usr/bin/env bash
# PB59 disposable MySQL 8.0.46 instance for A1-A5 / U6 / U7 (#80 7277122950). NOT RUN; owner approval required.
#
#   disposable_mysql.sh check    --daemon-user U --client-group G --parent DIR       (read-only preconditions)
#   disposable_mysql.sh start    --daemon-user U --client-group G --parent DIR       (prints the instance root)
#   disposable_mysql.sh teardown --daemon-user U --root DIR
#
# start and teardown refuse unless PB59_NATIVE_APPROVAL is "owner-approved:<numeric GitHub comment id>".
# Every mysqld/mysql call uses --no-defaults (no /etc/mysql, ~/.my.cnf or MYSQL_* option files). The instance is
# socket-only (--skip-networking, X Protocol off) inside a fresh mktemp tree; nothing outside that tree is written.
# It never reads owner data, configs or credentials, and it installs nothing.
set -euo pipefail
umask 077

EXPECTED_VERSION="8.0.46-0ubuntu0.24.04.5"
MYSQLD=/usr/sbin/mysqld
ROOT_PATTERN='^pb59-mysql\.[A-Za-z0-9]{10}$'

die() { echo "refused: $*" >&2; exit 2; }

approved() {
    [[ "${PB59_NATIVE_APPROVAL:-}" =~ ^owner-approved:[0-9]{6,20}$ ]] || die "no owner approval token"
}

parse() {
    DAEMON_USER="" CLIENT_GROUP="" PARENT="" ROOT=""
    while (($#)); do
        case "$1" in
            --daemon-user) DAEMON_USER="${2:?}"; shift 2 ;;
            --client-group) CLIENT_GROUP="${2:?}"; shift 2 ;;
            --parent) PARENT="${2:?}"; shift 2 ;;
            --root) ROOT="${2:?}"; shift 2 ;;
            *) die "unknown argument" ;;
        esac
    done
}

check_daemon_user() {
    [[ "$DAEMON_USER" =~ ^[a-z_][a-z0-9_-]{0,31}$ ]] || die "daemon user name"
    local uid shell
    uid=$(id -u -- "$DAEMON_USER" 2>/dev/null) || die "daemon user does not exist"
    [[ "$uid" != 0 ]] || die "daemon user is root"
    shell=$(getent passwd -- "$DAEMON_USER" | cut -d: -f7)
    [[ "$shell" == /usr/sbin/nologin || "$shell" == /bin/false ]] || die "daemon user has a login shell"
}

check() {
    check_daemon_user
    [[ "$CLIENT_GROUP" =~ ^[a-z_][a-z0-9_-]{0,31}$ ]] && getent group -- "$CLIENT_GROUP" >/dev/null \
        || die "client group missing"
    [[ "$PARENT" == /* && -d "$PARENT" && ! -L "$PARENT" ]] || die "parent must be an existing absolute directory"
    [[ "$(stat -c %u "$PARENT")" == 0 && $(( 0$(stat -c %a "$PARENT") & 022 )) == 0 ]] \
        || die "parent must be root-owned and not group/world writable"
    local version
    version=$("$MYSQLD" --no-defaults --version | awk '{print $3}')
    [[ "$version" == "$EXPECTED_VERSION" ]] || die "mysqld version $version is not $EXPECTED_VERSION"
    if pgrep -x mysqld >/dev/null; then die "another mysqld is running; refusing to share the host"; fi
    echo "check: ok (mysqld $version, daemon user $DAEMON_USER, client group $CLIENT_GROUP, parent $PARENT)" >&2
}

start() {
    approved
    check
    ROOT=$(mktemp -d -- "$PARENT/pb59-mysql.XXXXXXXXXX")
    local data="$ROOT/data" sock="$ROOT/run/mysqld.sock" pidf="$ROOT/run/mysqld.pid" log="$ROOT/error.log"
    mkdir -- "$ROOT/run" "$ROOT/nofiles"
    # Root tree: daemon user + client group may traverse; nobody else. data/ and nofiles/ are daemon-only.
    chown -- "$DAEMON_USER:$CLIENT_GROUP" "$ROOT" "$ROOT/run"
    chmod 0750 -- "$ROOT" "$ROOT/run"
    chown -- "$DAEMON_USER" "$ROOT/nofiles"
    chmod 0700 -- "$ROOT/nofiles"
    touch -- "$log"; chown -- "$DAEMON_USER" "$log"; chmod 0600 -- "$log"
    "$MYSQLD" --no-defaults --initialize-insecure --user="$DAEMON_USER" --datadir="$data" --log-error="$log"
    # mysqld creates data/ 0750 with the daemon's primary group; the client group must never read it (30 Nov run).
    chmod 0700 -- "$data"
    "$MYSQLD" --no-defaults --user="$DAEMON_USER" --datadir="$data" --socket="$sock" --pid-file="$pidf" \
        --log-error="$log" --skip-networking --mysqlx=OFF --skip-name-resolve --secure-file-priv="$ROOT/nofiles" \
        --local-infile=0 --default-time-zone=+00:00 &
    local child=$! i
    for i in $(seq 1 60); do
        [[ -S "$sock" && -s "$pidf" ]] && break
        kill -0 "$child" 2>/dev/null || die "mysqld exited early; see $log"
        sleep 0.5
    done
    [[ -S "$sock" && -s "$pidf" ]] || { kill -TERM "$child"; die "mysqld did not come up"; }
    local pid; pid=$(<"$pidf")
    [[ "$pid" == "$child" ]] || { kill -TERM "$child"; die "pid file $pid is not the started child $child"; }
    [[ "$(readlink -- "/proc/$pid/exe")" == "$MYSQLD" ]] || die "pid $pid is not $MYSQLD"
    [[ "$(stat -c %U "/proc/$pid")" == "$DAEMON_USER" ]] || die "mysqld is not running as $DAEMON_USER"
    # chmod the socket so only the client group can connect.
    chgrp -- "$CLIENT_GROUP" "$sock"; chmod 0660 -- "$sock"
    {
        echo "ROOT=$ROOT"; echo "DATA=$data"; echo "SOCK=$sock"; echo "PIDFILE=$pidf"; echo "PID=$pid"
        echo "STARTTIME=$(awk '{print $22}' "/proc/$pid/stat")"; echo "DAEMON_USER=$DAEMON_USER"
        echo "APPROVAL=$PB59_NATIVE_APPROVAL"
    } > "$ROOT/instance.env"
    chmod 0600 -- "$ROOT/instance.env"
    echo "$ROOT"
}

teardown() {
    approved
    check_daemon_user
    [[ "$ROOT" == /* && ! -L "$ROOT" && -d "$ROOT" ]] || die "root must be an existing absolute directory"
    [[ "$(basename -- "$ROOT")" =~ $ROOT_PATTERN ]] || die "root is not a generated pb59-mysql tree"
    [[ "$(realpath -- "$ROOT")" == "$ROOT" ]] || die "root is not canonical"
    [[ "$(stat -c %U "$ROOT")" == "$DAEMON_USER" ]] || die "root not owned by the daemon user"
    local env="$ROOT/instance.env" ROOT_R DATA SOCK PIDFILE PID STARTTIME
    [[ -f "$env" && ! -L "$env" ]] || die "instance.env missing"
    ROOT_R=$(sed -n 's/^ROOT=//p' "$env"); DATA=$(sed -n 's/^DATA=//p' "$env"); SOCK=$(sed -n 's/^SOCK=//p' "$env")
    PIDFILE=$(sed -n 's/^PIDFILE=//p' "$env"); PID=$(sed -n 's/^PID=//p' "$env")
    STARTTIME=$(sed -n 's/^STARTTIME=//p' "$env")
    [[ "$ROOT_R" == "$ROOT" && "$DATA" == "$ROOT/data" && "$SOCK" == "$ROOT/run/mysqld.sock" &&
       "$PIDFILE" == "$ROOT/run/mysqld.pid" && "$PID" =~ ^[0-9]+$ ]] || die "instance.env does not describe this root"
    if [[ -d "/proc/$PID" ]]; then
        [[ "$(awk '{print $22}' "/proc/$PID/stat")" == "$STARTTIME" ]] || die "pid $PID was reused; not touching it"
        [[ "$(readlink -- "/proc/$PID/exe")" == "$MYSQLD" ]] || die "pid $PID is not mysqld"
        tr '\0' '\n' < "/proc/$PID/cmdline" | grep -qxF -- "--datadir=$DATA" || die "pid $PID serves another datadir"
        [[ "$(<"$PIDFILE")" == "$PID" ]] || die "pid file changed"
        mysqladmin --no-defaults --socket="$SOCK" --user=root shutdown || true
        local i
        for i in $(seq 1 60); do [[ -d "/proc/$PID" ]] || break; sleep 0.5; done
        if [[ -d "/proc/$PID" ]]; then
            [[ "$(awk '{print $22}' "/proc/$PID/stat")" == "$STARTTIME" ]] && kill -TERM -- "$PID"
            sleep 5
            [[ -d "/proc/$PID" ]] && die "mysqld $PID still running; root left in place"
        fi
    fi
    if pgrep -f -- "--datadir=$DATA" >/dev/null; then die "a process still serves $DATA"; fi
    rm -rf --one-file-system -- "$ROOT"
    [[ ! -e "$ROOT" ]] || die "root not removed"
    echo "teardown: ok ($ROOT removed; pid $PID gone)"
}

cmd="${1:-}"; shift || true
parse "$@"
case "$cmd" in
    check) check ;;
    start) start ;;
    teardown) teardown ;;
    *) die "usage: check|start|teardown" ;;
esac
