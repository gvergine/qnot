#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# All tests before a release: a clean build and image for both
# architectures, then the lab with TCP, with SCTP on one link and with SCTP
# on two links, x86_64 and aarch64le in parallel, and the latency test alone
# at the end.
#
#   tests/lab/release.sh [<log directory>]      (default: build/release-tests)
#
# Loads the SDP from ~/qnx800 if it is not loaded yet (QNX_SDP=<dir> to
# change it). CPUS=<list/list/...> sets the CPUs of the latency test.
# Prints one line per run and exits with 0 if everything passes.
# Does not start while another lab runs: nodes of two labs on one network
# have the same names and addresses, and disturb each other.
# Stop it with Ctrl-C or kill -TERM: it stops the lab runs it started.

set -u
cd "$(dirname "$0")/../.." || exit 2
LOGS=${1:-build/release-tests}
CPUS=${CPUS:-0-3/4-7/8-11}
ARCHS="x86_64 aarch64le"

if [ -z "${QNX_TARGET:-}" ]; then
    . "${QNX_SDP:-$HOME/qnx800}/qnxsdp-env.sh" >/dev/null || exit 2
fi

stop() {
    trap - INT TERM
    echo "stopping the lab runs" >&2
    # The lab.py processes are children of the background jobs.
    local j
    for j in $(jobs -p); do
        pkill -TERM -P "$j"
    done
    wait
    exit 130
}
trap stop INT TERM

# Exit if a lab.py runs, or a node is left on one of the networks used here.
check_alone() {
    local other
    other=$(pgrep -af '^[^ ]*python[^ ]* ([^ ]+ )*([^ ]*/)?lab\.py( |$)'
            pgrep -af '^[^ ]*qemu-system.*mcast=230\.0\.0\.1:[12]52[12],')
    if [ -n "$other" ]; then
        echo "another lab is running, wait for its end or stop it:" >&2
        echo "$other" | cut -c1-150 >&2
        exit 2
    fi
}

check_alone
mkdir -p "$LOGS" || exit 2
failed=0

# Build and image, from scratch, so nothing of an older SDP is left.
for a in $ARCHS; do
    echo "$(date +%T) build $a"
    rm -rf "build/qnx-$a" "install/$a" "install/$a.ifs"
    { cmake --preset "qnx-$a" && cmake --build "build/qnx-$a" &&
      cmake --install "build/qnx-$a" &&
      mkifs -r install "tests/lab/buildfiles/$a.ifs.build" "install/$a.ifs"
    } > "$LOGS/build-$a.log" 2>&1 || {
        echo "build $a: FAIL, see $LOGS/build-$a.log"
        exit 1
    }
done

# lab <arch> <port> <name> <lab.py arguments...>
lab() {
    local a=$1 port=$2 name=$3
    shift 3
    python3 tests/lab/lab.py --arch "$a" --ifs "install/$a.ifs" \
        --check "install/$a/bin/qnot-check" --mcast "230.0.0.1:$port" "$@" \
        > "$LOGS/$a-$name.log" 2>&1
    local rc=$?
    echo "$(date +%T) $a $name: $([ $rc = 0 ] && echo pass || echo FAIL) ($(tail -1 "$LOGS/$a-$name.log"))"
    return $rc
}

# The two architectures run at the same time, each on its own network.
pair() {
    local name=$1
    shift
    lab x86_64 1521 "$name" "$@" &
    local x=$!
    lab aarch64le 1522 "$name" "$@" &
    local y=$!
    wait $x || failed=1
    wait $y || failed=1
}

check_alone                             # one may have started meanwhile
echo "$(date +%T) lab, logs in $LOGS"
pair tcp
pair sctp-1-link --transport sctp --links 1
pair sctp-2-links --transport sctp --links 2
lab x86_64 1521 latency latency --cpus "$CPUS" &
wait $! || failed=1

if [ $failed = 0 ]; then
    echo "$(date +%T) all passed"
else
    echo "$(date +%T) failures: grep -n '^FAIL' $LOGS/*.log"
fi
exit $failed
