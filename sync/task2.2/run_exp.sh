#!/bin/bash
# run_exp.sh — прогон экспериментов 5.1–5.4 для всех папок
# usage: ./run_exp.sh <step> [seconds]
#   step = 5.1 | 5.2 | 5.3 | 5.4
#   seconds по умолчанию 30

BASE=~/osilab1/os/sync/task2.2
SEC=${2:-30}
STEP=$1
DIRS=(d spinloc mutex ConditionalVarible semafor)

cd "$BASE" || { echo "no $BASE"; exit 1; }

# --- вспомогательная функция: пересобрать и прогнать один вариант ---
run_one() {
    local dir=$1 tag=$2
    cd "$BASE/$dir" || return
    make >/dev/null 2>&1 || gcc -O2 -pthread queue.c queue-threads.c -o queue-threads
    local run="run_${tag}.log" tm="time_${tag}.log"
    /usr/bin/time -v timeout "$SEC" stdbuf -oL ./queue-threads > "$run" 2> "$tm"

    local u s e c
    u=$(grep "User time"       "$tm" | awk '{print $4}')
    s=$(grep "System time"     "$tm" | awk '{print $4}')
    e=$(grep -E "Elapsed \(wall" "$tm" | awk '{print $8}')
    c=$(grep -E "Percent of CPU" "$tm" | awk '{print $6}')
    local last; last=$(grep "queue stats" "$run" | tail -n 1)
    local err;  err=$(grep -c ERROR "$run")

    printf "%-20s | %-10s | user=%-7s sys=%-7s elapsed=%-8s cpu=%-5s | %s | OK=%s\n" \
        "$dir" "$tag" "$u" "$s" "$e" "$c" "$last" "$([ "$err" -eq 0 ] && echo Да || echo Нет)"
    cd "$BASE"
}

# --- сохранить оригиналы ---
for d in "${DIRS[@]}"; do
    [ -f "$BASE/$d/queue-threads.c.bak" ] || cp "$BASE/$d/queue-threads.c" "$BASE/$d/queue-threads.c.bak"
done

echo "================= STEP $STEP ================="
echo "variant              | tag        | time                          | last_stats | OK"
echo "--------------------------------------------------------------------------------------------------------"

case "$STEP" in
  # ---------------------------------------------------------------- 5.1
  5.1)
    for d in "${DIRS[@]}"; do
        for n in 1000 10000 100000 1000000; do
            sed -i "s/queue_init([0-9]*)/queue_init($n)/" "$BASE/$d/queue-threads.c"
            run_one "$d" "n${n}"
        done
        cp "$BASE/$d/queue-threads.c.bak" "$BASE/$d/queue-threads.c"
        cd "$BASE/$d" && make >/dev/null 2>&1
    done
    ;;

  # ---------------------------------------------------------------- 5.2
  5.2)
    for d in "${DIRS[@]}"; do
        # 1/0 — как было (базовая)
        run_one "$d" "cpu10"
        # 1/1 — writer на то же ядро, что reader
        sed -i 's/set_cpu(2);/set_cpu(1);/' "$BASE/$d/queue-threads.c"
        run_one "$d" "cpu11"
        cp "$BASE/$d/queue-threads.c.bak" "$BASE/$d/queue-threads.c"
        cd "$BASE/$d" && make >/dev/null 2>&1
    done
    ;;

  # ---------------------------------------------------------------- 5.3
  5.3)
    for d in "${DIRS[@]}"; do
        # без yield — если в исходнике его нет, это базовая; если есть (d) — уже есть
        run_one "$d" "yield_base"
        # с yield — вставляем sched_yield() перед созданием writer'а
        # (если уже есть — не дублируем)
        if ! grep -q '^[[:space:]]*sched_yield();' "$BASE/$d/queue-threads.c"; then
            sed -i '/err = pthread_create(&tid_writer/i \    sched_yield();' "$BASE/$d/queue-threads.c"
        fi
        run_one "$d" "yield_on"
        cp "$BASE/$d/queue-threads.c.bak" "$BASE/$d/queue-threads.c"
        cd "$BASE/$d" && make >/dev/null 2>&1
    done
    ;;

  # ---------------------------------------------------------------- 5.4
  5.4)
    for d in "${DIRS[@]}"; do
        # без usleep — базовая
        run_one "$d" "sleep_no"
        # с usleep(1) каждые 1000 записей
        if ! grep -q 'i % 1000 == 0' "$BASE/$d/queue-threads.c"; then
            sed -i 's|^\(\s*\)int ok = queue_add(q, i);|\1if (i % 1000 == 0) usleep(1);\n\1int ok = queue_add(q, i);|' \
                "$BASE/$d/queue-threads.c"
        fi
        run_one "$d" "sleep_1000"
        cp "$BASE/$d/queue-threads.c.bak" "$BASE/$d/queue-threads.c"
        cd "$BASE/$d" && make >/dev/null 2>&1
    done
    ;;

  *)
    echo "usage: $0 {5.1|5.2|5.3|5.4} [seconds]"
    exit 1
    ;;
esac

# --- восстановить оригиналы на всякий случай ---
for d in "${DIRS[@]}"; do
    cp "$BASE/$d/queue-threads.c.bak" "$BASE/$d/queue-threads.c"
    cd "$BASE/$d" && make >/dev/null 2>&1
done

echo "================= DONE $STEP ================="
