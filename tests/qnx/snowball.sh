#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Demo: a snowball rolls over the consoles of all nodes and grows on each one.
#
#   snowball.sh [<columns>]
#
# The script runs on one node. The snowball is a file, /tmp/snowball. The script
# moves it from node to node and adds 1 MiB on each. It draws the ball on
# /net/<node>/dev/ser1. Columns is the width of the consoles (default 60).

columns=${1:-60}
E=$(print -n '\033')
floor=10                                # row below the ball

# Sets width, height and the lines l1 to l8 for size $1 and rotation $2.
shape() {
    case $1$2 in
    10) set -- 4  ' __ ' '(_*)' ;;
    11) set -- 4  ' __ ' '(*_)' ;;
    20) set -- 8  '  .--.  ' ' / *  \ ' ' \   */ ' "  '--'  " ;;
    21) set -- 8  '  .--.  ' ' /  * \ ' ' \*   / ' "  '--'  " ;;
    30) set -- 12 '   .----.   ' ' /  *     \ ' '|       *  |' \
                  '|   *      |' ' \      * / ' "   '----'   " ;;
    31) set -- 12 '   .----.   ' ' /     *  \ ' '|  *       |' \
                  '|      *   |' ' \ *      / ' "   '----'   " ;;
    *0) set -- 18 '     .------.     ' "  .-'   *    '-.  " \
                  ' /          *   \ ' '|   *            |' \
                  '|          *     |' ' \    *         / ' \
                  "  '-.     *  .-'  " "     '------'     " ;;
    *)  set -- 18 '     .------.     ' "  .-'    *   '-.  " \
                  ' /   *          \ ' '|            *   |' \
                  '|     *          |' ' \         *    / ' \
                  "  '-.  *     .-'  " "     '------'     " ;;
    esac
    width=$1 height=$(($# - 1))
    l1=$2 l2=$3 l3=$4 l4=$5 l5=$6 l6=$7 l7=$8 l8=$9
}

# Rolls a ball of size $1 over the console on descriptor 3. Each frame is one
# write.
roll() {
    x=1 turn=0
    while shape $1 $turn; [ $((x + width)) -lt $columns ]; do
        frame= i=1
        while [ $i -le $height ]; do
            eval "line=\$l$i"
            frame="$frame$E[$((floor - height + i - 1));${x}H  $line"
            i=$((i + 1))
        done
        print -rn -- "$frame" >&3
        sleep 0.06
        x=$((x + 2)) turn=$((1 - turn))
    done
}

ground=
while [ ${#ground} -lt $columns ]; do ground="$ground~"; done

count=0
for node in $(ls /net); do
    print -rn -- "$E[2J$E[?25l$E[$floor;1H$ground" > /net/$node/dev/ser1
    count=$((count + 1))
done

size=0 ball=
for node in $(ls /net); do
    size=$((size + 1))
    { [ -z "$ball" ] || cat $ball
      dd if=/dev/urandom bs=1048576 count=1 2>/dev/null
    } > /net/$node/tmp/snowball || exit 1
    [ -z "$ball" ] || rm $ball
    ball=/net/$node/tmp/snowball

    exec 3> /net/$node/dev/ser1
    print -rn -- "$E[$((floor + 1));1H$node: /tmp/snowball, $size MiB" >&3
    roll $size
    # The last ball stays. The others leave an empty console.
    [ $size = $count ] || print -rn -- "$E[2J$E[$floor;1H$ground" >&3
done
print -r -- "$E[$((floor + 3));1H$E[?25h" >&3
[ $node = $(hostname) ] || print -rn -- "$E[$((floor + 3));1H$E[?25h"
