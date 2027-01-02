# Turns the GPU desktop of a test machine on and off (docs/graphics/pc-gpu-test.md). Run as root:
#
#   sh /data/composer/gpu-desktop.sh on | off | status
#
# "on" runs the screen test and the compute test first and starts nothing unless both pass in this run, then
# turns page flips on and starts the composer in scene mode. Nothing is remembered: after a restart the desktop
# is drawn by the CPU until this is run again. Whatever fails, the CPU desktop is left as it was.
D=/data/composer
P=$D/gpu-desktop.pid             # the composer this script started; only root writes in $D
# A composer is a process whose program is exactly this file (the last column of /proc/procs). Its task may be
# called anything, so nothing is ever chosen by name.
E=' /data/composer/composer$'

if test "$(whoami)" != root; then echo "gpu-desktop: run it as root (su)"; exit 1; fi

if test "$1" = status; then
    screenflip status
    composer status
    exit 0
fi

if test "$1" = off; then
    service stop gpudesktop > /dev/null 2>&1      # or it would start the composer again
    if test -f $P; then
        K=$(cat $P)
        if grep "^$K .*$E" /proc/procs > /dev/null; then kill $K; fi
    fi
    for i in $(grep "$E" /proc/procs | cut -d" " -f1); do kill $i; done
    N=0
    while grep "$E" /proc/procs > /dev/null && test $N -lt 10; do sleep 1; N=$((N + 1)); done
    if grep "$E" /proc/procs > /dev/null; then
        echo "gpu-desktop: the composer is still there; page flips are left on. Restart the machine"
        exit 1
    fi
    rm -f $P
    screenflip off
    echo "gpu-desktop: off, the CPU draws the desktop"
    exit 0
fi

if test "$1" != on; then echo "usage: sh $D/gpu-desktop.sh on | off | status"; exit 2; fi

if composer status | grep ": composing" > /dev/null; then echo "gpu-desktop: already on"; exit 0; fi
if test ! -f $D/composer; then echo "gpu-desktop: $D/composer is missing"; exit 1; fi

service stop gpudesktop > /dev/null 2>&1
composer reset                              # by hand only: what failed before is forgotten
rm -f /data/system/gpu-desktop.mark         # asked for by hand: the next boot may try again
echo "gpu-desktop: the screen test, about 10 s"
if screenflip test 5; then :; else
    echo "gpu-desktop: not turned on, the screen test failed"
    exit 1
fi
echo "gpu-desktop: the compute test"
/data/apps/vkcompute/app.elf > /tmp/gpu-desktop.txt 2>&1
cat /tmp/gpu-desktop.txt
if grep "vkcompute: PASS" /tmp/gpu-desktop.txt > /dev/null; then :; else
    echo "gpu-desktop: not turned on, the compute test failed"
    exit 1
fi

if screenflip on && composer mode scene; then
    $D/composer > $D/composer.log 2>&1 &
    sleep 1
    grep "$E" /proc/procs | cut -d" " -f1 > $P
    N=0
    while test $N -lt 10; do
        sleep 1
        if composer status | grep ": composing" > /dev/null; then
            echo "gpu-desktop: on. Turn it off with: sh $D/gpu-desktop.sh off"
            exit 0
        fi
        N=$((N + 1))
    done
    cat $D/composer.log
    for i in $(grep "$E" /proc/procs | cut -d" " -f1); do kill $i; done
    sleep 2
    if grep "$E" /proc/procs > /dev/null; then
        echo "gpu-desktop: not turned on, and the composer is still there; restart the machine"
        exit 1
    fi
    rm -f $P
fi
screenflip off
echo "gpu-desktop: not turned on, the CPU draws the desktop"
exit 1
