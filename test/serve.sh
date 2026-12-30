#!/usr/bin/env bash
# serve.sh [--owner PID] [--listen] [--diagnose] DIR [ARG...]
#   Start `./rayforce -p 0 ARG...` in the background: it listens on a free
#   port the kernel picks and names it on stderr ("listening on *:PORT").
#   Once it has (and, without --listen, answers the IPC handshake), write PORT
#   to DIR/port, the pid to DIR/pid and its start time to DIR/start.  Exit 0
#   then, 1 when the server did not come up.  The server's stdout and stderr
#   go to DIR/server.log.  --listen is for a server that refuses an anonymous
#   handshake (-u/-U): it is ready once it listens.
#   --diagnose uses python3 to preserve the child wait result for --report.
# serve.sh --report DIR
#   Report this start's state, recorded signals and a bounded log suffix.
# serve.sh --stop DIR [SIG]
#   Send SIG (default TERM) to the server DIR names, only if it is still the
#   process that was started (its start time is unchanged), and wait until it
#   is gone and its watchdog has removed the files named after it, so DIR can
#   hold the next server at once.  Exit 0 when both are gone (or were already),
#   1 when not.
# serve.sh [--owner PID] --tie PID DIR
#   Give an already started process (a test's helper) the same lifetime as a
#   server: stopped when the test that asked for it is gone.
# serve.sh --port
#   Print a TCP port nothing uses, for a test that needs a refused connect.
#   Exit 1 when none was found.
#
# For .rfl tests that spawn servers (`(.sys.exec "test/serve.sh /tmp/x ...")`):
# a fixed port is shared by every suite on the host, so two suites running at
# once connected to, and killed, each other's servers (#1140).  The kernel
# hands each server a port no other socket holds, in the same bind, so no
# port is chosen before it is bound and nothing can take it in between.  The
# kernel takes those ports, and the local ports of outgoing connections, from
# its ephemeral range; --port draws outside it (procfs on Linux, sysctl on
# macOS), so no server of the tests and no client socket comes to hold a port
# a test expects a refused connect on.  Where fewer than 1024 ports lie
# outside the range, --port draws from the whole unprivileged range, and a
# server or client may then hold the drawn port by chance.  Two tests may
# draw the same one: neither listens on it.
#
# Cleanup does not depend on the test reaching its last line: a test stops at
# its first failing assertion, and a run can be interrupted.  Until the server
# is handed over, a trap stops it on any exit of this script; after, a watchdog
# stops it (TERM, then KILL) as soon as the test process that asked for it is
# gone, or after RAY_SERVE_MAX_S seconds.  Once the server is gone, however it
# went, the watchdog removes DIR/port, DIR/start, DIR/pid and, last, DIR/watch
# (its own pid and start time), unless DIR/pid names another server by then.
# A pid is taken for the same process only while its start time is the one
# recorded, so neither the watchdog nor --stop signals a process that reused
# the pid.  A test that ends normally stops its server itself (--stop), never
# by pattern.
#
# bash 3.2 (macOS) compatible: no associative arrays, no ${var,,}, BSD ps.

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

# Keep the actual wait result: a shell's 137 alone cannot distinguish exit
# 137 from SIGKILL. Only the pid travels over the startup pipe. Keep the
# record open so a late exit cannot write into a subsequent run's file.
supervise() {
    python3 - "$dir" "$off" "$@" 2>/dev/null <<'PY' &
import os, signal, subprocess, sys

directory, offset = sys.argv[1:3]
with open(directory + "/.serve-child", "x") as record, open(directory + "/server.log", "ab") as log:
    child = subprocess.Popen(["./rayforce", "-p", "0"] + sys.argv[3:],
                             stdin=subprocess.DEVNULL, stdout=log, stderr=log)
    try:
        signal.signal(signal.SIGHUP, signal.SIG_IGN)
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        print(child.pid, os.getpid(), int(offset), file=record, flush=True)
        print(child.pid, flush=True)
        os.close(1)
        print(child.wait(), file=record)
    finally:
        if child.poll() is None:
            child.kill()
            child.wait()
PY
}

# Record successful signal requests, not a conclusion about what killed
# the child. In particular a TERM handler may exit normally.
send_signal() {
    local d=$1 p=$2 sig=$3 source=$4
    if kill -"$sig" "$p" 2>/dev/null && [ -n "$d" ] && [ -f "$d/.serve-child" ]; then
        echo "$p $source $sig" >> "$d/.serve-signals"
    fi
}

report() {
    local d=$1 p supervisor off rc s who sig sent= state=unknown size i
    if [ ! -f "$d/.serve-child" ] || ! read -r p supervisor off < "$d/.serve-child" ||
       ! [[ $p =~ ^[1-9][0-9]*$ && $off =~ ^[0-9]+$ ]]; then
        echo "server: unknown"
        return
    fi
    # The socket can close just before wait returns. Bound the grace period
    # even if the supervisor died or the server is still answering.
    for i in 0 1 2 3 4 5 6; do
        [ "$i" = 0 ] || sleep 0.05
        { read -r s _ && read -r rc; } 2>/dev/null < "$d/.serve-child" && break
    done
    if [ "$s" != "$p" ]; then
        echo "server pid=$p: unknown"
        return
    fi
    if [[ $rc =~ ^-?[0-9]+$ ]]; then
        if [ "$rc" -lt 0 ]; then
            state="signal $((-rc)) (status $((128 - rc)))"
        else
            state="exited $rc"
        fi
    elif [ "$(cat "$d/pid" 2>/dev/null)" = "$p" ] && same "$p" "$(cat "$d/start" 2>/dev/null)"; then
        state="still running"
    fi
    while read -r s who sig; do
        [ "$s" = "$p" ] && sent="$sent $who $sig"
    done 2>/dev/null < "$d/.serve-signals"
    echo "server pid=$p: $state; serve.sh signals sent:${sent:- none recorded}"
    # Only the last line from this start, capped even for an unterminated
    # line. Never copy terminal escapes or binary payloads to the worker.
    if [ -f "$d/server.log" ]; then
        size=$(wc -c < "$d/server.log")
        size=$((size - off))
        [ "$size" -le 256 ] || size=256
        if [ "$size" -gt 0 ]; then
            printf 'server.log tail: '
            tail -c "$size" "$d/server.log" | tail -n 1 | LC_ALL=C tr -c '[:print:]' ' '
            echo
        fi
    fi
}

# Stop pid $1, which started at $2, once owner $3 is gone, $1 is gone, or the
# lifetime runs out; then remove the files in dir $4 (none for --tie), if they
# are still this server's, DIR/watch last: --stop waits for that.  kill -0
# every 0.2 s, and every second the start times, which catch a reused pid.
# Detached, with INT/TERM/HUP of its group ignored: it outlives the test it
# guards.
watch() {
    local pid=$1 pstart=$2 owner=$3 d=$4 ostart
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
            send_signal "$d" "$pid" TERM watchdog
            for _ in 1 2 3 4 5 6 7 8 9 10; do
                same "$pid" "$pstart" || break
                sleep 0.2
            done
            same "$pid" "$pstart" && send_signal "$d" "$pid" KILL watchdog
        fi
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

if [ "$1" = --report ]; then
    [ -n "$2" ] || exit 1
    report "$2"
    exit 0
fi

# Whether no socket uses TCP port $1 as its local port: listening, connected
# or in TIME_WAIT (ss).  Without ss, whether nothing listens on it.
if command -v ss >/dev/null 2>&1 && ss -Htan >/dev/null 2>&1; then
    free() { [ -z "$(ss -Htan "sport = :$1" 2>/dev/null)" ]; }
else
    free() { ! (exec 3<>"/dev/tcp/127.0.0.1/$1") 2>/dev/null; }
fi

# A port outside the kernel's ephemeral range that no socket uses: port; 1
# when 200 candidates gave none.
draw() {
    local a b lo1 hi1 lo2 hi2 n1 n2 c r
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
    for _ in $(seq 200); do
        r=$(( (RANDOM << 15 | RANDOM) % (n1 + n2) ))
        if [ "$r" -lt "$n1" ]; then c=$((lo1 + r)); else c=$((lo2 + r - n1)); fi
        free "$c" && { port=$c; return 0; }
    done
    return 1
}

case "$1" in
    --stop)
        d=$2; sig=${3:-TERM}
        p=$(cat "$d/pid" 2>/dev/null); s=$(cat "$d/start" 2>/dev/null)
        if [ -n "$p" ] && same "$p" "$s"; then
            send_signal "$d" "$p" "$sig" --stop
            for _ in $(seq 200); do
                same "$p" "$s" || break
                sleep 0.05
            done
            same "$p" "$s" && exit 1
        fi
        unwatched "$d"
        exit ;;
    --port)
        draw || exit 1
        echo "$port"
        exit 0 ;;
esac

owner=
listen_only=
diagnose=
while :; do
    case "$1" in
        --owner) owner=$2; shift 2 ;;
        --diagnose) diagnose=1; shift ;;
        --listen) listen_only=1; shift ;;
        *) break ;;
    esac
done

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

# Whether the server on port $1 answers the IPC handshake (version byte and an
# empty credential): listen(2) comes before the startup script and the poll
# loop, and an .ipc.open sent in between can time out.
answers() {
    bash -c 'exec 3<>"/dev/tcp/127.0.0.1/$1" && printf "\004\000" >&3 && read -t 2 -n 1 -u 3 _' \
        _ "$1" 2>/dev/null
}

pid=
cleanup() {
    if [ -n "$pid" ]; then
        send_signal "$dir" "$pid" KILL startup
        wait "$pid" 2>/dev/null
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

# The port is read from what this start appends to the log: a line an
# earlier server in DIR printed lies before off.
log=$dir/server.log
: >> "$log" || exit 1
off=$(wc -c < "$log")
if [ -f "$dir/.serve-child" ] || [ -f "$dir/.serve-signals" ]; then
    rm -f "$dir/.serve-child" "$dir/.serve-signals" || exit 1
fi
if [ -n "$diagnose" ]; then
    pid=$(supervise "$@")
    [ -n "$pid" ] || exit 1
else
    ./rayforce -p 0 "$@" </dev/null >>"$log" 2>&1 &
    pid=$!
fi
port=
for _ in $(seq 400); do
    # complete lines only: the line is written in more than one piece
    n=$(tail -c +$((off + 1)) "$log" | wc -l)
    # awk, not head -n: BSD head refuses a count of 0
    port=$(tail -c +$((off + 1)) "$log" | awk -v n="$n" 'NR <= n + 0' | sed -n 's/^listening on .*:\([0-9][0-9]*\)$/\1/p' | head -n 1)
    [ -n "$port" ] && break
    kill -0 "$pid" 2>/dev/null || exit 1                             # it did not listen
    sleep 0.05
done
[ -n "$port" ] || exit 1                                             # the trap stops it
if [ -z "$listen_only" ]; then
    ok=
    for _ in $(seq 100); do
        answers "$port" && { ok=1; break; }
        kill -0 "$pid" 2>/dev/null || break
        sleep 0.1
    done
    [ -n "$ok" ] || exit 1
fi
start=$(started "$pid")
echo "$port" > "$dir/port"
echo "$pid" > "$dir/pid"
echo "$start" > "$dir/start"
watch "$pid" "$start" "$owner" "$dir"
pid=                                                                 # handed over
exit 0
