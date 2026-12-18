#!/bin/bash

QFILE="queue-threads.c"
QFUNC="queue.c"
OUTDIR="results"
LOG="$OUTDIR/all_results.txt"

mkdir -p "$OUTDIR"
> "$LOG"

log() {
    echo "$@" | tee -a "$LOG"
}

run_one() {
    local title="$1"
    local N="$2"
    local iter="$3"
    local cpu_r="$4"
    local cpu_w="$5"
    local yield="$6"
    local tag="$7"

    log ""
    log "================================================================"
    log " $title"
    log " max_count=$N  N_ITER=$iter  reader_cpu=$cpu_r  writer_cpu=$cpu_w  sched_yield=$yield"
    log "================================================================"

    sed -i "s/queue_init([0-9]*)/queue_init($N)/" "$QFILE"
    sed -i "s/#define N_ITER [0-9]*/#define N_ITER $iter/" "$QFILE"

    sed -i 's/set_cpu([0-9]*);/set_cpu(PLACEHOLDER);/' "$QFILE"
    sed -i "0,/set_cpu(PLACEHOLDER);/s//set_cpu($cpu_r);/" "$QFILE"
    sed -i "0,/set_cpu(PLACEHOLDER);/s//set_cpu($cpu_w);/" "$QFILE"

    if [ "$yield" = "on" ]; then
        sed -i 's/^\( *\)\/\/ sched_yield();/\1sched_yield();/' "$QFILE"
    else
        sed -i 's/^\( *\)sched_yield();/\1\/\/ sched_yield();/' "$QFILE"
    fi

    make -s queue-threads 2>&1 | tee -a "$LOG"

    local raw="$OUTDIR/${tag}_raw.txt"
    timeout 60 ./queue-threads > "$raw" 2>&1
    local rc=$?

    local annotated="$OUTDIR/${tag}_annotated.txt"

    awk -v rc="$rc" '
    BEGIN {
        printf "anya@myprecious:~/osilab1/os/sync/task2.1$ timeout 60 ./queue-threads 2>&1 | head -30\n"
    }
    {
        line = $0
        annotation = ""

        if (line ~ /queue stats:/) {
            n = split(line, a, /[();]/)
            add_att = a[2]; gsub(/ /, "", add_att); gsub(/[^0-9]/, "", add_att)
            get_att = a[3]; gsub(/ /, "", get_att); gsub(/[^0-9]/, "", get_att)
            size = line; sub(/.*current size /, "", size); sub(/;.*/, "", size)
            counts = line; sub(/.*counts \(/, "", counts); sub(/\).*/, "", counts)
            split(counts, c, " ")
            add_cnt = c[1]; get_cnt = c[2]; diff_cnt = c[3]

            if (size + 0 > 0 && diff_cnt + 0 != 0) {
                annotation = "   <- застрявший элемент (size=" size ", add-get=" diff_cnt ")"
            } else if (add_att + 0 < get_att + 0 && add_att + 0 > 0) {
                ratio = int(get_att / add_att)
                annotation = "   <- get_attempts в " ratio " раз больше add_attempts, отрицательная разница попыток"
            }
        }
        printf "%s%s\n", line, annotation
    }
    END {
        printf "anya@myprecious:~/osilab1/os/sync/task2.1$ \n"
    }
    ' "$raw" > "$annotated"

    head -30 "$annotated" | tee -a "$LOG"

    local summary="$OUTDIR/${tag}_summary.txt"
    {
        echo "tag: $tag"
        echo "title: $title"
        echo "max_count=$N N_ITER=$iter reader_cpu=$cpu_r writer_cpu=$cpu_w sched_yield=$yield"
        echo "rc=$rc"
        echo "errors=$(grep -c ERROR "$raw")"
        echo "--- final stats ---"
        grep "queue stats" "$raw" | tail -1
    } > "$summary"
    cat "$summary" | tee -a "$LOG"
}

run_one "Базовый (как в отчёте)"            5       1000    0 1 on  "base"
run_one "Размер очереди 1000"              1000    1000    0 1 on  "size_1000"
run_one "Размер очереди 10000"             10000   1000    0 1 on  "size_10000"
run_one "Размер очереди 100000"            100000  1000    0 1 on  "size_100000"
run_one "Размер очереди 1000000"           1000000 1000    0 1 on  "size_1000000"
run_one "Один CPU (оба на CPU 1)"          5       1000    1 1 on  "one_cpu"
run_one "Разные CPU (0 и 1)"               5       1000    0 1 on  "diff_cpu"
run_one "С sched_yield()"                  5       1000    0 1 on  "with_yield"
run_one "Без sched_yield()"                5       1000    0 1 off "without_yield"

sed -i "s/queue_init([0-9]*)/queue_init(5)/" "$QFILE"
sed -i "s/#define N_ITER [0-9]*/#define N_ITER 1000/" "$QFILE"
sed -i 's/set_cpu([0-9]*);/set_cpu(PLACEHOLDER);/' "$QFILE"
sed -i "0,/set_cpu(PLACEHOLDER);/s//set_cpu(0);/" "$QFILE"
sed -i "0,/set_cpu(PLACEHOLDER);/s//set_cpu(1);/" "$QFILE"
sed -i 's/^\( *\)\/\/ sched_yield();/\1sched_yield();/' "$QFILE"
make -s queue-threads

log ""
log "================================================================"
log " Готово. Все результаты в $LOG"
log " Отдельные файлы: $OUTDIR/*_annotated.txt (с пометками)"
log "                  $OUTDIR/*_summary.txt   (rc, errors, финальная статистика)"
log "================================================================"
