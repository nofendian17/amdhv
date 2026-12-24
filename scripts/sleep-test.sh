#!/bin/bash
#
# sleep-test.sh - run one S3 sleep/wake cycle and check the AMDHV counters.
#
#   ./scripts/sleep-test.sh                     # dry run: print the current state
#   sudo ./scripts/sleep-test.sh --go           # sleep now, then verify after wake
#   sudo ./scripts/sleep-test.sh --go --down-lan
#
# Options:
#   --go          really sleep (needs root); without it this is a dry run
#   --down-lan    bring the LAN interface down before sleeping and back up after
#                 (diagnostic: the host is woken by a PCIe PME from the RTL8125
#                 behind PT23, so this isolates the NIC as the wake source)
#   --lan IF      interface for --down-lan (default: en0)
#   --settle SEC  seconds to wait for the sleep transition (default: 45)
#   --no-smoke    skip the amdhv-smoke run after the wake
#
# The host sleeps for --settle seconds. If the wake was a dark wake (typical when
# the RTL8125 fires a PME), the script declares user activity with caffeinate so
# the framework finishes the full wake; otherwise wake the machine by hand. The
# script keeps running across the sleep and checks the state afterwards.
#
# A pass needs all of:
#   kern.sleep_abs_time changed and is non-zero   (the host really entered S3)
#   sleepEvents and wakeEvents increased          (the kext saw the transition)
#   vmInvalidExits and assertFailures are 0
#   amdhv-smoke still passes (unless --no-smoke)
#
# Exit 0 = pass, 1 = the host did not sleep or a counter is wrong, 2 = bad usage.
set -eu

HERE="$(cd "$(dirname "$0")/.." && pwd)"
AMD_INFO="${AMD_INFO:-$HERE/build/amdhv-info}"
SMOKE="${SMOKE:-$HERE/build/amdhv-smoke}"
GO=0
RUN_SMOKE=1
DOWN_LAN=0
LAN_IF=en0
SETTLE=45

while [ "$#" -gt 0 ]; do
    case "$1" in
        --go)       GO=1 ; shift ;;
        --no-smoke) RUN_SMOKE=0 ; shift ;;
        --down-lan) DOWN_LAN=1 ; shift ;;
        --lan)      [ "$#" -ge 2 ] || { echo "--lan needs an interface name" >&2; exit 2; }
                    LAN_IF="$2" ; shift 2 ;;
        --settle)   [ "$#" -ge 2 ] || { echo "--settle needs a number" >&2; exit 2; }
                    SETTLE="$2" ; shift 2 ;;
        -h|--help)  awk 'NR>1 && /^set -eu$/ {exit} NR>1 {print}' "$0"; exit 0 ;;
        *)          echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

case "$SETTLE" in
    ''|*[!0-9]*) echo "--settle needs a whole number of seconds" >&2; exit 2 ;;
esac

[ -x "$AMD_INFO" ] || { echo "build/amdhv-info is missing; run 'make tools'" >&2; exit 1; }

# get <key> <snapshot>: read a key=value line from a snapshot file.
get() { awk -F= -v k="$1" '$1 == k { print $2; exit }' "$2"; }

# num <text>: keep digits only, so kernel structs and empty output reduce to a number.
num() { printf '%s' "${1//[!0-9]/}"; }

# snapshot <file>: everything the pass/fail check and a later comparison needs.
snapshot()
{
    {
        echo "time=$(date '+%Y-%m-%d %H:%M:%S')"
        echo "sleep_abs_time=$(num "$(sysctl -n kern.sleep_abs_time 2>/dev/null)")"
        echo "hibernatecount=$(num "$(sysctl -n kern.hibernatecount 2>/dev/null)")"
        "$AMD_INFO" stats 2>/dev/null \
            | sed -n 's/^ *\([A-Za-z][A-Za-z]*\) *: *\([0-9][0-9]*\)$/\1=\2/p' \
            | grep -E '^(sleepEvents|wakeEvents|vmInvalidExits|assertFailures|enableFailures)=' || true
    } > "$1"
}

print_state() { echo "state:"; sed 's/^/  /' "$1"; }

report_preventers()
{
    if pmset -g assertions 2>/dev/null | grep -qE 'PreventSystemSleep +[1-9]'; then
        echo "note: a PreventSystemSleep assertion is active; the host may refuse to sleep"
    fi
    pmset -g assertions 2>/dev/null \
        | sed -n 's/^[[:space:]]*Kernel Idle sleep preventers:[[:space:]]*//p' \
        | sed 's/^/note: kernel idle sleep preventers: /'
}

BEFORE=$(mktemp "${TMPDIR:-/tmp}/amdhv-sleep-before.XXXXXX")
AFTER=$(mktemp "${TMPDIR:-/tmp}/amdhv-sleep-after.XXXXXX")
LAN_DOWN=0
cleanup()
{
    rm -f "$BEFORE" "$AFTER"
    if [ "$LAN_DOWN" = 1 ] && [ "$(id -u)" = 0 ]; then
        ifconfig "$LAN_IF" up 2>/dev/null || true
    fi
}
trap cleanup EXIT

snapshot "$BEFORE"
print_state "$BEFORE"
report_preventers

echo
echo "last sleep/wake events:"
pmset -g log 2>/dev/null | grep -E "Entering Sleep state|Wake from|DarkWake from" | tail -4 || true

if [ "$GO" = 0 ]; then
    echo
    echo "dry run only. To sleep now:"
    echo "  sudo $0 --go            # plain run"
    echo "  sudo $0 --go --down-lan # also drop $LAN_IF before sleeping"
    exit 0
fi

[ "$(id -u)" = 0 ] || { echo "run with sudo: sudo $0 --go" >&2; exit 1; }

if [ "$DOWN_LAN" = 1 ]; then
    echo
    echo "bringing $LAN_IF down before sleeping (isolates the NIC wake source)"
    ifconfig "$LAN_IF" down || { echo "ifconfig $LAN_IF down failed" >&2; exit 1; }
    LAN_DOWN=1
fi

echo
echo "sleeping now; wake the machine by hand (keyboard or power button)..."
pmset sleepnow || { echo "pmset sleepnow failed" >&2; exit 1; }

# pmset returns before the machine is down, and com.apple.powermanagement.darkwakelinger
# holds the transition for ~15 s. Declaring user activity before S3 is actually reached
# aborts the sleep (the log then shows "DarkWake from Invalid"), so wait for the only
# reliable signal that the host slept: kern.sleep_abs_time changing. This process is
# frozen while the host is asleep, so the check runs right after the wake.
before_abs_sleep=$(num "$(get sleep_abs_time "$BEFORE")")
deadline=$((SECONDS + SETTLE + 60))
while :; do
    now_abs_sleep=$(num "$(sysctl -n kern.sleep_abs_time 2>/dev/null)")
    [ "${now_abs_sleep:-0}" -ne 0 ] && [ "$now_abs_sleep" != "$before_abs_sleep" ] && break
    if [ "$SECONDS" -ge "$deadline" ]; then
        echo "note: the host did not enter S3 within $((SETTLE + 60))s; not promoting the wake" >&2
        break
    fi
    sleep 1
done

# A dark wake does not deliver kIOMessageSystemHasPoweredOn, so declare chosen
# user activity to make the framework do a full wake and move the wake counter.
if command -v caffeinate >/dev/null 2>&1; then
    caffeinate -u -t 2 || true
    sleep 3
fi

if [ "$LAN_DOWN" = 1 ]; then
    ifconfig "$LAN_IF" up 2>/dev/null || true
    LAN_DOWN=0
fi

snapshot "$AFTER"
echo
print_state "$AFTER"
echo
echo "sleep/wake sysctls after the cycle:"
sysctl kern.sleeptime kern.sleep_abs_time kern.hibernatecount 2>/dev/null || true

before_abs=$(num "$(get sleep_abs_time "$BEFORE")")
after_abs=$(num "$(get sleep_abs_time "$AFTER")")
before_se=$(num "$(get sleepEvents "$BEFORE")")
after_se=$(num "$(get sleepEvents "$AFTER")")
before_we=$(num "$(get wakeEvents "$BEFORE")")
after_we=$(num "$(get wakeEvents "$AFTER")")
after_inv=$(num "$(get vmInvalidExits "$AFTER")")
after_asrt=$(num "$(get assertFailures "$AFTER")")

fail=0
if [ "${after_abs:-0}" -eq 0 ] || [ "${after_abs:-0}" = "${before_abs:-0}" ]; then
    echo "FAIL: kern.sleep_abs_time did not change ($before_abs -> $after_abs); the host did not enter S3" >&2
    fail=1
fi
if [ "${after_se:-0}" -le "${before_se:-0}" ]; then
    echo "FAIL: sleepEvents did not increase ($before_se -> $after_se)" >&2
    fail=1
fi
if [ "${after_we:-0}" -le "${before_we:-0}" ]; then
    echo "FAIL: wakeEvents did not increase ($before_we -> $after_we)" >&2
    fail=1
fi
if [ "${after_inv:-1}" != 0 ] || [ "${after_asrt:-1}" != 0 ]; then
    echo "FAIL: vmInvalidExits=$after_inv assertFailures=$after_asrt" >&2
    fail=1
fi

echo
echo "wake reason:"
pmset -g log 2>/dev/null | grep -E "Wake from|DarkWake from" | tail -3 || true

if [ "$RUN_SMOKE" = 1 ] && [ -x "$SMOKE" ]; then
    echo
    if "$SMOKE" >/dev/null 2>&1; then
        echo "amdhv-smoke: PASS"
    else
        echo "amdhv-smoke: FAIL (run it directly to see which check)" >&2
        fail=1
    fi
fi

if [ "$fail" = 0 ]; then
    echo
    echo "PASS: the host slept, woke, and the AMDHV counters are clean"
else
    echo
    echo "FAIL: see the messages above; the wake reason usually names the device that fired" >&2
fi
exit "$fail"
