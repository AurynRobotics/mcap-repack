#!/usr/bin/env bash
# run.sh: tests the converter with small synthetic files. Exit 0 only if all tests pass.
# Build first: `cmake --build build` and `make -C bench build/verify`.
# Environment: as for check.sh. OUT_DIR needs a few MB and must be on a file system with sparse files.
# RUN_BIG=1 adds the test of an attachment above 4 GiB: it needs 4.2 GB of memory and 5 GB in OUT_DIR, and takes 45 s.
set -uo pipefail
export PYTHONDONTWRITEBYTECODE=1
here=$(cd "$(dirname "$0")" && pwd)
export MCAP_REPACK=${MCAP_REPACK:-$here/../build/mcap-repack}
tmp=$(mktemp -d "${OUT_DIR:-${TMPDIR:-/tmp}}/mcap-repack-test.XXXXXX")
trap 'wait; rm -rf "$tmp"' EXIT
export OUT_DIR=$tmp
mcap=${MCAP:-mcap}
python3 "$here/make_files.py" "$tmp/files" || exit 1
good=$tmp/files/good/mixed.mcap
failures=$tmp/failures
: >"$failures"

ok() { echo "ok    $1"; }
bad() { echo "FAIL  $1: $2"; echo "$1" >>"$failures"; }

# stops <name> <pattern> <output> <command...>: the command must fail with a message, and leave no file in the folder of
# the output other than the ones that were there.
stops() {
  local name=$1 pattern=$2 folder before log
  folder=$(dirname "$3")
  shift 3
  before=$(ls -A "$folder")
  log=$("$@" 2>&1 >/dev/null)
  local code=$?
  if [ $code -ne 1 ]; then bad "$name" "exit code $code, expected 1"
  elif ! grep -qE "^mcap-repack: .*($pattern)" <<<"$log"; then bad "$name" "message: $log"
  elif [ "$(ls -A "$folder")" != "$before" ]; then bad "$name" "files left: $(ls -A "$folder")"
  else ok "$name"; fi
}
new() { mktemp -d "$tmp/work.XXXXXX"; }

# The heavy tests run at the same time as the others.
(
  d=$(new)
  stops huge-message "the readers cannot open a chunk above 2 GiB" "$d/out" \
    "$MCAP_REPACK" "$tmp/files/heavy/huge-message.mcap" "$d/out"
) &
(
  d=$(new)
  json=$(LC_ALL=C /usr/bin/time -v -o "$d/time" "$MCAP_REPACK" "$tmp/files/heavy/empty-messages.mcap" "$d/out")
  peak=$(sed -n 's/.*Maximum resident set size (kbytes): //p' "$d/time")
  if [[ $json != *'"messages":2000000,"chunks":245,'* ]]; then bad empty-messages "$json"
  elif [ "$peak" -ge 100000 ]; then bad empty-messages "peak memory $peak kB"
  else ok "empty-messages (peak memory $peak kB)"; fi
) &

(
  if log=$(python3 "$here/check_layout.py" "$MCAP_REPACK" "$tmp" 2>&1); then echo "$log"
  else echo "$log" | grep '^ok'; bad layout "$(echo "$log" | grep -v '^ok' | tail -n 1)"; fi
) &

# Files of the Go CLI: it writes the summary copy of a channel with sorted metadata keys.
"$mcap" recover "$tmp/files/good/library-zstd.mcap" -o "$tmp/files/good/go-recover.mcap" >/dev/null 2>&1 ||
  bad go-recover "mcap recover failed"
cp "$tmp/files/good/library-lz4.mcap" "$tmp/files/good/go-add.mcap"
"$mcap" add attachment "$tmp/files/good/go-add.mcap" -f "$here/run.sh" >/dev/null 2>&1 || bad go-add "mcap add failed"

# Files that must be converted.
for file in "$tmp"/files/good/*.mcap; do
  name=$(basename "$file" .mcap)
  for options in "" "--batch-bytes 1000 --run-bytes 3000 --large-threshold 800 --window-secs 0.1"; do
    # shellcheck disable=SC2086
    if log=$("$here/check.sh" "$file" $options 2>&1); then ok "$name $options"; else bad "$name $options" "$log"; fi
  done
done

# Files that must stop the run.
for file in "$tmp"/files/bad/*.mcap; do
  d=$(new)
  stops "$(basename "$file" .mcap)" "$(cat "${file%.mcap}.txt")" "$d/out" "$MCAP_REPACK" "$file" "$d/out"
done

# Options.
d=$(new)
stops "schema after the message, other batch size" "unknown schema id 1" "$d/out" \
  "$MCAP_REPACK" "$tmp/files/bad/schema-after-message.mcap" "$d/out" --batch-bytes 1
for option in --batch-bytes --large-threshold --run-bytes; do
  stops "$option above 1 GiB" "$option must be" "$d/out" "$MCAP_REPACK" "$good" "$d/out" $option 1073741825
  if "$MCAP_REPACK" "$good" "$d/out" $option 1073741824 >/dev/null; then ok "$option 1 GiB"; else bad "$option 1 GiB" "failed"; fi
  rm -f "$d/out"
done
stops "--window-secs too large" "--window-secs is out of range" "$d/out" "$MCAP_REPACK" "$good" "$d/out" --window-secs 1e10
stops "--window-secs nan" "--window-secs is out of range" "$d/out" "$MCAP_REPACK" "$good" "$d/out" --window-secs nan
stops "--window-secs too small" "--window-secs is out of range" "$d/out" "$MCAP_REPACK" "$good" "$d/out" --window-secs 0.0009999999

# Output paths that cannot be a file. The stale file shows that nothing was cleaned before the stop.
d=$(new)
mkdir "$d/sub"
mkfifo "$d/fifo"
for name in "" . .. "$d/sub/" "$d/sub/." "$d/sub/.." "$d/none/"; do
  stops "output path '${name/$d/DIR}'" "has no file name" "$d/x" "$MCAP_REPACK" "$good" "$name"
done
for name in sub fifo; do
  echo data >"$d/$name.mcap-repack-tmp.stale1"
  stops "output is a $name" "is not a regular file" "$d/x" timeout 10 "$MCAP_REPACK" "$good" "$d/$name"
done
stops "output is a device" "is not a regular file" "$d/x" "$MCAP_REPACK" "$good" /dev/null

# An older output that is a symlink to a file with the name of a temporary file.
d=$(new)
echo data >"$d/x.mcap-repack-tmp.backup"
ln -s x.mcap-repack-tmp.backup "$d/x"
if "$MCAP_REPACK" "$good" "$d/x" >/dev/null && [ ! -L "$d/x" ] && [ -f "$d/x" ] &&
  [ "$(cat "$d/x.mcap-repack-tmp.backup")" = data ]; then ok "a symlink is replaced, its target is kept"
else bad "a symlink is replaced, its target is kept" "$(ls -lA "$d")"; fi

# The temporary file. No run touches a file that it did not create.
d=$(new)
cp "$good" "$d/x.partial"
if "$MCAP_REPACK" "$d/x.partial" "$d/x" >/dev/null && cmp -s "$good" "$d/x.partial" &&
  [ "$(ls -A "$d" | tr '\n' ' ')" = "x x.partial " ]; then ok "input x.partial, output x"
else bad "input x.partial, output x" "$(ls -A "$d")"; fi
rm "$d/x"
stops "wrong input beside a foreign x.partial" "cannot open the input" "$d/x" "$MCAP_REPACK" "$d/none" "$d/x"
stops "damaged input beside a foreign x.partial" "CRC of the data" "$d/x" \
  "$MCAP_REPACK" "$tmp/files/bad/data-crc.mcap" "$d/x"
if cmp -s "$good" "$d/x.partial"; then ok "the foreign x.partial is untouched"
else bad "the foreign x.partial is untouched" "changed or removed"; fi

echo old >"$d/x"
stops "an error with an older output" "CRC of the data" "$d/x" "$MCAP_REPACK" "$tmp/files/bad/data-crc.mcap" "$d/x"
if [ "$(cat "$d/x")" = old ]; then ok "the older output is untouched"; else bad "the older output is untouched" "changed"; fi

ln -s x.partial "$d/link"
stops "the output is the input" "are the same file" "$d/x" "$MCAP_REPACK" "$d/x.partial" "$d/link"
if cmp -s "$good" "$d/x.partial"; then ok "the input is untouched"; else bad "the input is untouched" "changed"; fi

d=$(new)
pids=()
for _ in 1 2 3 4; do "$MCAP_REPACK" "$good" "$d/out" >/dev/null & pids+=($!); done
result=0
for pid in "${pids[@]}"; do wait "$pid" || result=1; done
"$MCAP_REPACK" "$good" "$d/alone" >/dev/null
if [ $result = 0 ] && cmp -s "$d/out" "$d/alone" && [ "$(ls -A "$d" | wc -l)" = 2 ]; then ok "four runs with one output"
else bad "four runs with one output" "$(ls -A "$d")"; fi
(umask 027 && "$MCAP_REPACK" "$good" "$d/mode" >/dev/null)
mode=$(stat -c %a "$d/mode")
if [ "$mode" = 640 ]; then ok "the mode of the output"; else bad "the mode of the output" "$mode"; fi

# Temporary files of killed runs. The running one is stopped, so that it holds its file.
d=$(new)
"$MCAP_REPACK" "$tmp/files/heavy/empty-messages.mcap" "$d/x" >/dev/null 2>&1 &
pid=$!
until ls "$d"/x.mcap-repack-tmp.?????? >/dev/null 2>&1 || ! kill -0 $pid 2>/dev/null; do sleep 0.01; done
kill -STOP $pid
running=$(cd "$d" && ls x.mcap-repack-tmp.??????)
foreign="x.partial x.partial.backup x.partial.abc123 x.mcap-repack-tmp x.mcap-repack-tmp.12345
  x.mcap-repack-tmp.1234567 y.mcap-repack-tmp.123456 xx.mcap-repack-tmp.123456
  x.mcap-repack-tmp.a.mcap x.mcap-repack-tmp.abc_12"
for name in $foreign x.mcap-repack-tmp.killed; do echo data >"$d/$name"; done
echo data >"$d/x.mcap-repack-tmp.rdonly"
chmod 0444 "$d/x.mcap-repack-tmp.rdonly"
mkdir "$d/x.mcap-repack-tmp.folder"
cp "$good" "$d/x.mcap-repack-tmp.input1"
"$MCAP_REPACK" "$d/x.mcap-repack-tmp.input1" "$d/x" >/dev/null || bad "stale files" "the run failed"
expected=$(printf '%s\n' $foreign x x.mcap-repack-tmp.folder x.mcap-repack-tmp.input1 "$running" | sort)
if [ "$(ls "$d" | sort)" = "$expected" ]; then ok "stale files: removed; the locked, the foreign and the input kept"
else bad "stale files" "$(diff <(echo "$expected") <(ls "$d" | sort))"; fi
kill -KILL $pid
wait $pid 2>/dev/null
"$MCAP_REPACK" "$good" "$d/x" >/dev/null
if [ -n "$running" ] && [ ! -e "$d/$running" ]; then ok "the file of a killed run is removed"
else bad "the file of a killed run is removed" "$running"; fi

# Errors of the disk.
d=$(new)
small=$tmp/files/good/no-message.mcap  # its output stays in the buffer until the flush
stops "no folder" "cannot open the folder" "$d/out" "$MCAP_REPACK" "$good" "$d/none/out"
stops "write error" "cannot write the output" "$d/out" bash -c 'trap "" XFSZ; ulimit -f 1; exec "$@"' - "$MCAP_REPACK" "$good" "$d/out"
stops "flush error" "cannot flush the output" "$d/out" bash -c 'trap "" XFSZ; ulimit -f 0; exec "$@"' - "$MCAP_REPACK" "$small" "$d/out"
${CC:-cc} -shared -fPIC -o "$tmp/faults.so" -xc - <<'C'
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <unistd.h>
static int is(const char* name, const char* value) {
  const char* found = getenv(name);
  return found && strcmp(found, value) == 0;
}
int fsync(int fd) {  /* the call number FAIL_FSYNC fails with FAIL_ERRNO */
  static int calls = 0;
  char call[16];
  (void)fd;
  snprintf(call, sizeof(call), "%d", ++calls);
  if (is("FAIL_FSYNC", call)) { errno = atoi(getenv("FAIL_ERRNO")); return -1; }
  return 0;
}
int rename(const char* from, const char* to) {
  if (is("RENAME", "error")) { errno = EIO; return -1; }
  if (is("RENAME", "needs-lock")) {  /* another process must not get the lock now */
    int fd = open(from, O_RDONLY);
    if (syscall(SYS_flock, fd, LOCK_EX | LOCK_NB) == 0) { errno = ENOLCK; return -1; }
    close(fd);
  }
  return syscall(SYS_rename, from, to);
}
int flock(int fd, int operation) {
  static int calls = 0;
  char link[64], path[4096], moved[4200];
  ssize_t size;
  if (is("FLOCK", "busy")) { errno = EWOULDBLOCK; return -1; }
  if (++calls == 1 && getenv("FLOCK")) {
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    size = readlink(link, path, sizeof(path) - 1);
    path[size < 0 ? 0 : size] = 0;
    if (is("FLOCK", "unlinked")) unlink(path);  /* another run has just removed the file as a stale one */
    if (is("FLOCK", "swapped")) {               /* the name now leads to another file */
      snprintf(moved, sizeof(moved), "%s.moved", path);
      syscall(SYS_rename, path, moved);
      close(open(path, O_CREAT | O_WRONLY, 0644));
    }
  }
  return syscall(SYS_flock, fd, operation);
}
C
faults() { env LD_PRELOAD="$tmp/faults.so" "$@"; }
stops "rename error" "cannot rename the temporary" "$d/out" faults RENAME=error "$MCAP_REPACK" "$good" "$d/out"
stops "no lock after 100 attempts" "after 100 attempts" "$d/out" faults FLOCK=busy timeout 10 "$MCAP_REPACK" "$good" "$d/out"
for fault in RENAME=needs-lock FLOCK=unlinked; do
  if log=$(faults $fault "$MCAP_REPACK" "$good" "$d/out" 2>&1) && [ "$(ls "$d")" = out ]; then ok "lock: $fault"
  else bad "lock: $fault" "$log, $(ls "$d")"; fi
  rm -f "$d/out"
done
d=$(new)
echo data >"$d/out.mcap-repack-tmp.stale1"
if faults FLOCK=swapped "$MCAP_REPACK" "$good" "$d/out" >/dev/null && [ -e "$d/out.mcap-repack-tmp.stale1" ] &&
  [ -e "$d/out.mcap-repack-tmp.stale1.moved" ]; then ok "a name that leads to another file since the open"
else bad "a name that leads to another file since the open" "$(ls "$d")"; fi
d=$(new)
stops "fsync error of the file" "cannot sync the output file" "$d/out" \
  faults FAIL_FSYNC=1 FAIL_ERRNO=5 "$MCAP_REPACK" "$good" "$d/out"
"$MCAP_REPACK" "$good" "$d/expected" >/dev/null
echo old >"$d/out"
stops "fsync error of the folder" "the output is complete, but the folder could not be synced" "$d/out" \
  faults FAIL_FSYNC=2 FAIL_ERRNO=5 "$MCAP_REPACK" "$good" "$d/out"
if cmp -s "$d/out" "$d/expected"; then ok "fsync error of the folder: the new output is there"
else bad "fsync error of the folder: the new output is there" "not equal"; fi
for error in 22 95; do  # EINVAL, ENOTSUP
  echo old >"$d/out"
  if log=$(faults FAIL_FSYNC=2 FAIL_ERRNO=$error "$MCAP_REPACK" "$good" "$d/out" 2>&1 >/dev/null) &&
    [ -z "$log" ] && cmp -s "$d/out" "$d/expected"; then ok "a file system without fsync of a folder ($error)"
  else bad "a file system without fsync of a folder ($error)" "$log"; fi
done
mkdir "$d/private"
echo old >"$d/private/out"
chmod 0300 "$d/private"
"$MCAP_REPACK" "$good" "$d/private/out" >/dev/null 2>"$d/log"
code=$?
chmod 0700 "$d/private"
if [ $code = 1 ] && grep -q "cannot open the folder" "$d/log" && [ "$(ls -A "$d/private")" = out ] &&
  [ "$(cat "$d/private/out")" = old ]; then ok "a folder of mode 0300 keeps the older output"
else bad "a folder of mode 0300 keeps the older output" "exit code $code, $(ls -A "$d/private")"; fi

wait
if [ "${RUN_BIG:-0}" = 1 ]; then  # alone, because of its memory
  d=$(new)
  big=$tmp/files/heavy/big-attachment
  stops big-attachment-bad "CRC of the attachment 'big' is wrong" "$d/out" "$MCAP_REPACK" "$big-bad.mcap" "$d/out"
  if log=$("$MCAP_REPACK" "$big.mcap" "$d/out" 2>&1 &&
    MCAP_CLI=$mcap "${VERIFY:-$here/../bench/build/verify}" "$big.mcap" "$d/out" 2>&1); then ok big-attachment
  else bad big-attachment "$log"; fi
fi
if [ -s "$failures" ]; then echo "FAILED: $(wc -l <"$failures") tests"; exit 1; fi
echo PASS
