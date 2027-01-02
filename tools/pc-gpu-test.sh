# The film and composer measurements of a test machine, in one command (docs/graphics/pc-gpu-test.md). Run as root:
#
#   sh /data/composer/pc-gpu-test.sh [--all] [--force] [--no-composer]
#
# It plays film.webm (1800 pictures, 30 s) in a window and, when F is pressed, full screen, drawn by the clock and
# by the frame events, first with the CPU desktop and then with the GPU composer in scene and in windows mode. It
# prints one table and writes it to result.txt. Every program it starts ends by itself; the screen then is the
# CPU desktop again. --all adds the pacing that waits for every picture to be shown. --force starts the composer
# although the GPU tests did not pass.
# The shell of the system holds 24 variables and does not split a variable into words: hence the short list of
# names and the written out "for" lists.
D=/data/composer
# The composer is found by the file it runs (the last column of /proc/procs), not by its task's name
E=' /data/composer/composer$'
ALL=0
FORCE=0
WANT=1
for i in $@; do
    if test $i = --all; then ALL=1; fi
    if test $i = --force; then FORCE=1; fi
    if test $i = --no-composer; then WANT=0; fi
done
if test ! -f $D/film.webm; then echo "pctest: $D/film.webm is missing"; exit 1; fi

echo "pctest, $(cat /proc/version)" > $D/result.txt
PASS=0
if test $WANT = 1; then
    if test -f $D/composer; then
        PASS=1
        echo "pctest: the screen test (screenflip), 10 s"
        if screenflip test 5 >> $D/result.txt; then :; else PASS=0; fi
        echo "pctest: the compute test (vkcompute)"
        /data/apps/vkcompute/app.elf > $D/vkcompute.txt 2>&1
        cat $D/vkcompute.txt >> $D/result.txt
        if grep "vkcompute: PASS" $D/vkcompute.txt > $D/alive.txt; then :; else PASS=0; fi
        rm -f $D/vkcompute.txt
        if test $PASS = 0; then
            if test $FORCE = 1; then
                PASS=1
            else
                echo "pctest: a GPU test failed, the composer is not started (--force starts it)" | tee -a $D/result.txt
            fi
        fi
    else
        echo "pctest: no composer in $D" | tee -a $D/result.txt
    fi
fi

echo "composer pacing place | shown dropped | player% server% composer% | memMB | screen frames" >> $D/result.txt
for MODE in off scene windows; do
    if test $MODE != off && test $PASS = 0; then continue; fi
    for PACING in clock frames shown; do
        if test $PACING = shown && test $ALL = 0; then continue; fi
        for PLACE in window full; do
            if test $MODE != off; then
                composer mode $MODE
                $D/composer for 50 > $D/composer.log 2>&1 &
                sleep 3
            fi
            if test $PLACE = full; then
                echo "pctest: >>> click the film and press F now <<<"
                notify send "GPU test" "Press F on this keyboard now (click the film first)" > /dev/null 2>&1
            fi
            guiperf reset
            video --bench $PACING $D/film.webm > $D/video.txt 2>&1 &
            sleep 6
            # processor time of 20 s: the second reading less the first
            V=0; G=0; C=0
            for i in $(grep " video " /proc/tasks | cut -d" " -f6); do V=$((V - i)); done
            for i in $(grep " gui " /proc/tasks | cut -d" " -f6); do G=$((G - i)); done
            for i in $(grep "$E" /proc/procs | cut -d" " -f5); do C=$((C - i)); done
            sleep 20
            for i in $(grep " video " /proc/tasks | cut -d" " -f6); do V=$((V + i)); done
            for i in $(grep " gui " /proc/tasks | cut -d" " -f6); do G=$((G + i)); done
            for i in $(grep "$E" /proc/procs | cut -d" " -f5); do C=$((C + i)); done
            M=$(grep MemUsed /proc/meminfo | tr -s " " | cut -d" " -f2)
            F=$(guiperf | grep wall_us | tr " " "\n" | grep "^frames=" | cut -d= -f2)
            # the film closes itself at its end; a player that does not is ended
            N=0
            while grep " video " /proc/tasks > $D/alive.txt && test $N -lt 30; do sleep 1; N=$((N + 1)); done
            for i in $(grep " video " /proc/tasks | cut -d" " -f1); do kill $i; done
            W=$PLACE
            if test $PLACE = full && grep ", window" $D/video.txt > $D/alive.txt; then W="window(noF)"; fi
            S=$MODE
            if test $MODE != off; then
                if grep "composer: " $D/composer.log > $D/alive.txt; then S="$MODE(ended-early)"; fi
                for i in $(grep "$E" /proc/procs | cut -d" " -f1); do kill $i; done
                cat $D/composer.log >> $D/composer-all.log
                sleep 2
            fi
            N="$(grep "pictures shown" $D/video.txt | cut -d" " -f2) $(grep "pictures shown" $D/video.txt | cut -d" " -f5)"
            echo "$S $PACING $W | $N | $((V / 200)) $((G / 200)) $((C / 200)) | $((M / 1024)) | $F" >> $D/result.txt
            echo "pctest: $MODE $PACING $PLACE done"
        done
    done
done
composer mode scene
composer status >> $D/result.txt
rm -f $D/video.txt $D/alive.txt $D/composer.log
echo "pctest: the table is in $D/result.txt"
cat $D/result.txt
