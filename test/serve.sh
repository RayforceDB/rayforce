#!/usr/bin/env bash
# serve.sh [--owner PID] [--listen] DIR [ARG...]
#   Start `./rayforce -p PORT ARG...` in the background on a TCP port no other
#   process holds.  Once that pid is the only one listening there, and (without
#   --listen) answers the IPC handshake, write PORT to DIR/port, the pid to
#   DIR/pid and its start time to DIR/start.  Exit 0 then, 1 when no port could
#   be had, 2 when listeners cannot be inspected here.  The server's stdout and
#   stderr go to DIR/server.log.  --listen is for a server that refuses an
#   anonymous handshake (-u/-U): it is ready once it listens.
# serve.sh --stop DIR [SIG]
#   Send SIG (default TERM) to the server DIR names, only if it is still the
#   process that was started (its start time is unchanged), and wait until it
#   is gone and its watchdog has removed the files named after it, so DIR can
#   hold the next server at once.  Exit 0 when both are gone (or were already),
#   1 when not.
# serve.sh [--owner PID] --tie PID DIR
#   Give an already started process (a test's helper) the same lifetime as a
#   server: stopped when the test that asked for it is gone.
# serve.sh [--owner PID] --port
#   Print a port no socket uses, reserved for the test that asked for it until
#   that process is gone, for a test that needs a refused connect or starts a
#   one-shot process on a port of its own.  Exit 1 when none could be had.
#
# For .rfl tests that spawn servers (`(.sys.exec "test/serve.sh /tmp/x ...")`):
# a fixed port is shared by every suite on the host, so two suites running at
# once connected to, and killed, each other's servers (#1140).  A port is drawn
# at random instead; one another process takes first makes our server's bind
# fail and the server exit, and the next one is tried.  The listener is checked
# to be ours alone, not merely open, so a client never reaches another suite's
# server.
#
# A port found free can be taken before the test binds it, and the bind fails
# with EADDRINUSE.  Two takers did that:
#  - the kernel, for the local port of each outgoing connection.  Its
#    ephemeral range can cover any fixed draw range (8192-65535 on some hosts),
#    and a port a client socket holds, open or in TIME_WAIT, refuses a connect,
#    so it looked free, yet fails the listener's bind;
#  - another worker of the run, or another suite on the host, drawing the same
#    port before the first one bound it.
# So a port is drawn outside the host's ephemeral range (procfs on Linux,
# sysctl on macOS; the whole unprivileged range only where nothing is left
# outside it), is skipped while any socket uses it (ss, where there is one;
# else while something listens on it), and is reserved first.
#
# A reservation is a symlink PORTS/PORT/GEN, PORTS = /tmp/rayforce_portres.UID,
# naming the test process by pid and start time ("free" once dropped).  Each
# port has a directory of its own, so reading its reservations is one small
# readdir, whatever the number of ports.  The newest GEN of a port is the
# one that counts; a draw takes the port, when that one is free or names a
# process that is gone, by creating GEN+1 with ln -s, which fails if it
# exists: of two draws that found it so, one gets it.  A draw that stalled
# between reading GEN and its ln can still create GEN+1 after a newer one
# was made (GEN+1 taken and removed meanwhile), so the port is its own only
# if its GEN is still the newest once made.  The newest GEN is never removed
# (only older ones are), so a GEN made late lands below it and is seen to.
# Nothing is deleted to take a port over, so a draw killed at any point
# leaves nothing that blocks the next one; the taker removes the older GENs.
# A --port reservation lasts as long as its test process; a server's is
# dropped by its watchdog, which adds a free GEN, once the server is gone.
# (Earlier versions kept PORT or PORT.GEN entries in /tmp/rayforce_ports.UID;
# a PORT that is not a directory is never reserved.)  RAY_SERVE_PORTS=LO-HI
# narrows the draw to those ports and RAY_SERVE_PORTS_DIR replaces PORTS
# (serve.sh's own test).
#
# Cleanup does not depend on the test reaching its last line: a test stops at
# its first failing assertion, and a run can be interrupted.  Until the server
# is handed over, a trap stops it on any exit of this script; after, a watchdog
# stops it (TERM, then KILL) as soon as the test process that asked for it is
# gone, or after RAY_SERVE_MAX_S seconds.  Once the server is gone, however it
# went, the watchdog removes DIR/port, DIR/start, DIR/pid and, last, DIR/watch
# (its own pid and start time), unless DIR/pid names another server by then.  A pid is taken for the same process only while its start time is
# the one recorded, so neither the watchdog nor --stop signals a process that
# reused the pid.  A test that ends normally stops its server itself
# (--stop), never by pattern.
#
# bash 3.2 (macOS) compatible: no associative arrays, no ${var,,}, BSD ps/lsof.

RAY_SERVE_MAX_S=900

# The start time of pid $1 (empty when it is gone): with the pid, what tells
# one process from a later one that reused its pid.
started() { ps -o lstart= -p "$1" 2>/dev/null; }

# Whether pid $1 is alive and still the process that started at $2.
same() { [ -n "$2" ] && [ "$(started "$1")" = "$2" ]; }

# The test process this script works for: the rfl runner's worker, whose
# per-process scratch root DIR lies under (TMPDIR/rayforce_t.<pid>/...);
# otherwise the nearest ancestor that is not a shell.
owner_of() {
    local d=$1 o
    case "$d" in
        */rayforce_t.[0-9]*)
            o=${d#*rayforce_t.}; o=${o%%/*}
            case "$o" in *[!0-9]*|'') ;; *) echo "$o"; return ;; esac ;;
    esac
    o=$PPID
    while [ -n "$o" ] && [ "$o" -gt 1 ]; do
        case "$(ps -o comm= -p "$o" 2>/dev/null)" in
            *sh|*bash|*dash|*zsh|sh|bash) o=$(ps -o ppid= -p "$o" 2>/dev/null | tr -d ' ') ;;
            *) echo "$o"; return ;;
        esac
    done
    echo "$PPID"
}

# Stop pid $1, which started at $2, once owner $3 is gone, $1 is gone, or the
# lifetime runs out; then drop the reservation of port $5 (none for --tie) and
# remove the files in dir $4 (none for --tie), if they are still this
# server's, DIR/watch last: --stop waits for that.  kill -0 every 0.2 s, and
# every second the start times, which catch a reused pid.
# Detached, with INT/TERM/HUP of its group ignored: it outlives the test it
# guards.
watch() {
    local pid=$1 pstart=$2 owner=$3 d=$4 port=$5 ostart
    ostart=$(started "$owner")
    (
        trap '' INT TERM HUP
        t=0
        while kill -0 "$owner" 2>/dev/null && kill -0 "$pid" 2>/dev/null \
              && [ "$t" -lt $((RAY_SERVE_MAX_S * 5)) ]; do
            if [ $((t % 5)) -eq 0 ]; then
                same "$owner" "$ostart" || break
                same "$pid" "$pstart" || break
            fi
            sleep 0.2
            t=$((t + 1))
        done
        if same "$pid" "$pstart"; then
            kill -TERM "$pid" 2>/dev/null
            for _ in 1 2 3 4 5 6 7 8 9 10; do
                same "$pid" "$pstart" || break
                sleep 0.2
            done
            same "$pid" "$pstart" && kill -KILL "$pid" 2>/dev/null
        fi
        [ -n "$port" ] && release "$port"
        if [ -n "$d" ] && [ "$(cat "$d/pid")" = "$pid" ]; then
            rm -f "$d/port" "$d/start" "$d/pid" "$d/watch"
        fi
    ) </dev/null >/dev/null 2>&1 &
    if [ -n "$d" ]; then { echo $!; started $!; } > "$d/watch"; fi
}

# Wait, 10 s at most, until the watchdog DIR $1 names has removed its files.
# There is none once DIR/watch is gone, or when the watchdog itself is.
unwatched() {
    local w s
    for _ in $(seq 200); do
        { read -r w && IFS= read -r s; } 2>/dev/null < "$1/watch" || return 0
        same "$w" "$s" || return 0
        sleep 0.05
    done
    return 1
}

# Whether no socket uses TCP port $1 as its local port: listening, connected
# or in TIME_WAIT (ss).  Without ss, whether nothing listens on it.
if command -v ss >/dev/null 2>&1 && ss -Htan >/dev/null 2>&1; then
    free() { [ -z "$(ss -Htan "sport = :$1" 2>/dev/null)" ]; }
else
    free() { ! (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null; }
fi

# The ports a draw takes: lo1-hi1 and lo2-hi2, n1 + n2 of them.  Outside the
# kernel's ephemeral range, unless RAY_SERVE_PORTS names them.
ports_init() {
    local a b
    case "$RAY_SERVE_PORTS" in
        *[!0-9-]*|'') ;;
        [0-9]*-[0-9]*)
            lo1=${RAY_SERVE_PORTS%-*} hi1=${RAY_SERVE_PORTS#*-} lo2=1 hi2=0
            n1=$((hi1 >= lo1 ? hi1 - lo1 + 1 : 0)) n2=0
            return ;;
    esac
    if [ -r /proc/sys/net/ipv4/ip_local_port_range ]; then
        # cat, not read: a shell reading it a byte at a time (dash) gets "8"
        set -- $(cat /proc/sys/net/ipv4/ip_local_port_range)
        a=$1 b=$2
    else
        a=$(sysctl -n net.inet.ip.portrange.first 2>/dev/null)
        b=$(sysctl -n net.inet.ip.portrange.last 2>/dev/null)
    fi
    case "$a" in ''|*[!0-9]*) a=32768 ;; esac
    case "$b" in ''|*[!0-9]*) b=65535 ;; esac
    lo1=1024 hi1=$((a - 1)) lo2=$((b + 1)) hi2=65535
    n1=$((hi1 >= lo1 ? hi1 - lo1 + 1 : 0))
    n2=$((hi2 >= lo2 ? hi2 - lo2 + 1 : 0))
    if [ $((n1 + n2)) -lt 1024 ]; then                # no room outside it
        lo1=1024 hi1=65535 n1=64512 n2=0
    fi
}

PORTS=${RAY_SERVE_PORTS_DIR:-/tmp/rayforce_portres.$(id -u)}

# The newest reservation of port $1: its GEN in gen (-1 when there is none)
# and what it names in cur (empty when it went meanwhile).
top() {
    local f g
    gen=-1 cur=
    for f in "$PORTS/$1"/*; do
        g=${f##*/}
        case "$g" in ''|*[!0-9]*) continue ;; esac
        [ "$g" -gt "$gen" ] && gen=$g
    done
    [ "$gen" -lt 0 ] || cur=$(readlink "$PORTS/$1/$gen" 2>/dev/null)
}

# Reserve port $1 for this draw (tag): 0 when it now holds it.  It can be had
# when it has no reservation, or a free one, or one whose process is gone.
reserve() {
    local d=$PORTS/$1 o s f g n
    [ -d "$d" ] || mkdir "$d" 2>/dev/null || [ -d "$d" ] || return 1
    top "$1"
    if [ "$gen" -ge 0 ]; then
        [ -n "$cur" ] || return 1                   # another draw moved it on
        if [ "$cur" != free ]; then
            o=${cur%%,*}; s=${cur#*,}; s=${s%,*}
            same "$o" "$s" && return 1
        fi
    fi
    n=$((gen + 1))
    ln -sn "$tag" "$d/$n" 2>/dev/null || return 1
    top "$1"                                         # still the newest?
    if [ "$gen" != "$n" ] || [ "$cur" != "$tag" ]; then
        [ "$gen" -gt "$n" ] && rm -f "$d/$n"         # made late, below the newest
        return 1
    fi
    for f in "$d"/*; do                              # the older ones count no more
        g=${f##*/}
        case "$g" in ''|*[!0-9]*) continue ;; esac
        [ "$g" -lt "$n" ] && rm -f "$f"
    done
    return 0
}

# Drop the reservation of port $1, if it is still this draw's.
release() {
    top "$1"
    [ "$cur" = "$tag" ] && ln -sn free "$PORTS/$1/$((gen + 1))" 2>/dev/null &&
        rm -f "$PORTS/$1/$gen"
}

# Draw a free port and reserve it for owner $owner: port, held; 1 when 200
# candidates gave none, or when no reservation can be made in PORTS (said on
# stderr).
draw() {
    local c r
    [ -n "$n1" ] || ports_init
    [ $((n1 + n2)) -gt 0 ] || return 1
    mkdir -p "$PORTS" 2>/dev/null
    if [ ! -d "$PORTS" ] || [ ! -O "$PORTS" ] || [ ! -w "$PORTS" ]; then
        echo "serve.sh: no port can be reserved: $PORTS is not a directory this user owns and can write" >&2
        return 1
    fi
    tag="$owner,$(started "$owner"),$$"
    for _ in $(seq 200); do
        r=$(( (RANDOM << 15 | RANDOM) % (n1 + n2) ))
        if [ "$r" -lt "$n1" ]; then c=$((lo1 + r)); else c=$((lo2 + r - n1)); fi
        reserve "$c" || continue
        free "$c" && { port=$c; return 0; }
        release "$c"
    done
    return 1
}

case "$1" in
    --stop)
        d=$2; sig=${3:-TERM}
        p=$(cat "$d/pid" 2>/dev/null); s=$(cat "$d/start" 2>/dev/null)
        if [ -n "$p" ] && same "$p" "$s"; then
            kill -"$sig" "$p" 2>/dev/null
            for _ in $(seq 200); do
                same "$p" "$s" || break
                sleep 0.05
            done
            same "$p" "$s" && exit 1
        fi
        unwatched "$d"
        exit ;;
esac

owner=
listen_only=
while :; do
    case "$1" in
        --owner) owner=$2; shift 2 ;;
        --listen) listen_only=1; shift ;;
        *) break ;;
    esac
done

if [ "$1" = "--port" ]; then
    [ -n "$owner" ] || owner=$(owner_of "")
    draw || exit 1
    echo "$port"
    exit 0
fi

if [ "$1" = "--tie" ]; then
    [ -n "$2" ] && [ -n "$3" ] || exit 1
    [ -n "$owner" ] || owner=$(owner_of "$3")
    watch "$2" "$(started "$2")" "$owner"
    exit 0
fi

dir=$1
shift
mkdir -p "$dir" || exit 1
[ -n "$owner" ] || owner=$(owner_of "$dir")

# Whether every socket listening on TCP port $2 is one pid $1 holds: a socket
# is the server's even when a child it spawned (a .sys.exec command) inherited
# it.  ss prints each socket once with all its holders; lsof prints a row per
# holder, so its socket addresses (the d field) are compared instead of pids.
if command -v ss >/dev/null 2>&1 && ss -Hltn >/dev/null 2>&1; then
    owns() {
        local l
        l=$(ss -Hltnp "sport = :$2" 2>/dev/null)
        [ -n "$l" ] && ! printf '%s\n' "$l" | grep -qv "pid=$1,"
    }
elif command -v lsof >/dev/null 2>&1; then
    owns() {
        lsof -nP -iTCP:"$2" -sTCP:LISTEN -F pd 2>/dev/null | awk -v want="$1" '
            /^p/ { p = substr($0, 2) }
            /^d/ { d = substr($0, 2); all[d] = 1; if (p == want) mine[d] = 1 }
            END  { n = 0
                   for (d in all) { if (!(d in mine)) exit 1; n++ }
                   exit n == 0 }'
    }
else
    echo "serve.sh: neither ss nor lsof can list listeners here" >&2
    exit 2
fi

# Whether the server on port $1 answers the IPC handshake (version byte and an
# empty credential): listen(2) comes before the startup script and the poll
# loop, and an .ipc.open sent in between can time out.
answers() {
    bash -c 'exec 3<>"/dev/tcp/127.0.0.1/$1" && printf "\004\000" >&3 && read -t 2 -n 1 -u 3 _' \
        _ "$1" 2>/dev/null
}

pid=
port=
cleanup() {
    if [ -n "$pid" ]; then
        kill -KILL "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
    fi
    [ -n "$port" ] && release "$port"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

for _ in $(seq 40); do
    draw || break
    ./rayforce -p "$port" "$@" </dev/null >>"$dir/server.log" 2>&1 &
    pid=$!
    for _ in $(seq 200); do
        kill -0 "$pid" 2>/dev/null || break                          # its bind failed
        if owns "$pid" "$port"; then
            if [ -z "$listen_only" ]; then
                ok=
                for _ in $(seq 100); do
                    answers "$port" && { ok=1; break; }
                    kill -0 "$pid" 2>/dev/null || break
                    sleep 0.1
                done
                [ -n "$ok" ] || exit 1                               # the trap stops it
            fi
            start=$(started "$pid")
            echo "$port" > "$dir/port"
            echo "$pid" > "$dir/pid"
            echo "$start" > "$dir/start"
            watch "$pid" "$start" "$owner" "$dir" "$port"
            pid= port=                                               # handed over
            exit 0
        fi
        sleep 0.05
    done
    cleanup
    pid= port=
done
exit 1
