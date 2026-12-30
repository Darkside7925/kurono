#!/bin/bash
# fuzz.sh [FIRST SEED] [LAST SEED] [SAVES]: random edits of a store with a power cut in most saves (kfs_edit_fuzz.cpp).
cd "$(dirname "$0")" && g++ -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize=alignment -fno-exceptions -w -o /tmp/kfsfuzz kfs_edit_fuzz.cpp ../../src/fs/kfs.cpp ../../src/fs/kfs_next.cpp || exit 1
export ASAN_OPTIONS=detect_leaks=0
seq "${1:-1}" "${2:-8}" | xargs -P "$(nproc)" -I{} sh -c '/tmp/kfsfuzz {} '"${3:-300}"' > /tmp/kfsf.{} 2>&1; r=$?; echo "seed {} rc=$r $(tail -1 /tmp/kfsf.{} | cut -c1-200)"; exit $r'
