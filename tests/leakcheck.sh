#!/bin/sh
# Repeatable backup/list/restore cycle against a local sshd + sftp-server,
# run under ASan/LSan. Exits non-zero on command failure or any sanitizer report.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BIN=${ASAN_BIN:-$ROOT/build/lifesaver-asan}
[ -x "$BIN" ] || { echo "leakcheck: ASan binary not found: $BIN" >&2; exit 2; }

SSHD=$(command -v sshd 2>/dev/null || true)
if [ -z "$SSHD" ]; then
    for p in /usr/sbin/sshd /usr/local/sbin/sshd /sbin/sshd; do
        [ -x "$p" ] && SSHD=$p && break
    done
fi
[ -n "$SSHD" ] || { echo "leakcheck: sshd not found" >&2; exit 2; }

SFTPSERVER=""
for p in /usr/lib/openssh/sftp-server /usr/libexec/openssh/sftp-server \
         /usr/libexec/sftp-server /usr/lib/ssh/sftp-server; do
    [ -x "$p" ] && SFTPSERVER=$p && break
done
[ -n "$SFTPSERVER" ] || { echo "leakcheck: sftp-server not found" >&2; exit 2; }

command -v ssh-keygen >/dev/null 2>&1 || {
    echo "leakcheck: ssh-keygen not found" >&2; exit 2;
}
for c in rsync ssh; do
    command -v "$c" >/dev/null 2>&1 || {
        echo "leakcheck: $c not found" >&2; exit 2;
    }
done
command -v ssh-agent >/dev/null 2>&1 || {
    echo "leakcheck: ssh-agent not found" >&2; exit 2;
}
command -v ssh-add >/dev/null 2>&1 || {
    echo "leakcheck: ssh-add not found" >&2; exit 2;
}

T=$(mktemp -d "${TMPDIR:-/tmp}/lifesaver-leakcheck.XXXXXX")
SSHD_PID=""
AGENT_PID=""
cleanup() {
    [ -n "$SSHD_PID" ] && kill "$SSHD_PID" 2>/dev/null || true
    [ -n "$AGENT_PID" ] && kill "$AGENT_PID" 2>/dev/null || true
    rm -rf "$T"
}
trap cleanup EXIT HUP INT TERM

PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')

mkdir -p "$T/home/.ssh" "$T/sshd" "$T/src/sub" "$T/out"
ssh-keygen -q -t ed25519 -N '' -f "$T/sshd/hostkey"
ssh-keygen -q -t ed25519 -N '' -f "$T/id"
cp "$T/id.pub" "$T/sshd/authorized_keys"

# Host key line for known_hosts (non-default port uses [host]:port syntax).
KEYLINE=$(awk '{print $1 " " $2}' "$T/sshd/hostkey.pub")
printf '[127.0.0.1]:%s %s\n' "$PORT" "$KEYLINE" > "$T/home/.ssh/known_hosts"

cat > "$T/sshd/config" <<EOF
Port $PORT
ListenAddress 127.0.0.1
HostKey $T/sshd/hostkey
AuthorizedKeysFile $T/sshd/authorized_keys
PidFile $T/sshd/pid
LogLevel ERROR
StrictModes no
UsePAM no
PasswordAuthentication no
PubkeyAuthentication yes
Subsystem sftp $SFTPSERVER
EOF

"$SSHD" -f "$T/sshd/config" -E "$T/sshd/log"
i=0
while [ ! -s "$T/sshd/pid" ] && [ "$i" -lt 100 ]; do
    sleep 0.05
    i=$((i + 1))
done
[ -s "$T/sshd/pid" ] || { cat "$T/sshd/log" >&2 || true; exit 1; }
SSHD_PID=$(cat "$T/sshd/pid")
sleep 0.2

eval "$(ssh-agent -s -a "$T/agent.sock" 2>/dev/null)" >/dev/null
AGENT_PID=${SSH_AGENT_PID:-}
ssh-add "$T/id" >/dev/null 2>&1

OUT="$T/stdout.txt"
ERR="$T/stderr.txt"

run_ls() {
    : > "$OUT"
    : > "$ERR"
    if ! ASAN_OPTIONS="detect_leaks=1:halt_on_error=1" \
         LSAN_OPTIONS="exitcode=23" \
         PYTHONDONTWRITEBYTECODE=1 \
         LIFESAVER_SSH_PORT="$PORT" \
         HOME="$T/home" \
         SSH_AUTH_SOCK="${SSH_AUTH_SOCK:-}" \
         "$BIN" "$@" >"$OUT" 2>"$ERR"; then
        cat "$OUT" "$ERR" >&2
        echo "leakcheck: command failed: lifesaver $*" >&2
        exit 1
    fi
    if grep -Eq 'ERROR: (Address|Leak)Sanitizer|LeakSanitizer|SUMMARY: AddressSanitizer' "$OUT" "$ERR"; then
        cat "$OUT" "$ERR" >&2
        echo "leakcheck: sanitizer report from: lifesaver $*" >&2
        exit 1
    fi
}

DEST="user1@127.0.0.1:$T/dest"

printf 'alpha\n' > "$T/src/a.txt"
printf 'beta\n' > "$T/src/sub/b.txt"

run_ls backup "$T/src" "$DEST"
mkdir -p "$T/dest/.tmp-stale-123/data"
printf 'junk\n' > "$T/dest/.tmp-stale-123/data/junk.txt"
sleep 1
printf 'alpha changed\n' > "$T/src/a.txt"
run_ls backup "$T/src" "$DEST"
[ ! -e "$T/dest/.tmp-stale-123" ] || { echo "leakcheck: stale temp not cleaned" >&2; exit 1; }

run_ls list "$DEST"
COUNT=$(wc -l < "$OUT" | tr -d ' ')
[ "$COUNT" = "2" ] || { echo "leakcheck: expected 2 snapshots, got $COUNT" >&2; exit 1; }
S1=$(tail -n 1 "$OUT")
S2=$(head -n 1 "$OUT")

run_ls list "$DEST" "$S1"
grep -qx 'a.txt' "$OUT" || { echo "leakcheck: missing a.txt in list" >&2; exit 1; }
grep -qx 'sub/b.txt' "$OUT" || { echo "leakcheck: missing sub/b.txt in list" >&2; exit 1; }
[ "$(head -n 1 "$OUT")" = "a.txt" ] || { echo "leakcheck: list not sorted" >&2; exit 1; }

run_ls verify "$DEST" "$S1"
grep -q "snapshot $S1: OK" "$OUT" || { echo "leakcheck: verify failed" >&2; exit 1; }

run_ls diff "$DEST" "$S1" "$S2"
grep -q '^changed  a.txt$' "$OUT" || { echo "leakcheck: diff failed" >&2; exit 1; }

run_ls backup --dry-run "$T/src" "$DEST"
grep -q '^hardlink  sub/b.txt$' "$OUT" || { echo "leakcheck: dry-run failed" >&2; exit 1; }

run_ls restore "$DEST" "$S1" "$T/out/whole"
[ "$(cat "$T/out/whole/a.txt")" = "alpha" ] || { echo "leakcheck: bad whole restore a.txt" >&2; exit 1; }
[ "$(cat "$T/out/whole/sub/b.txt")" = "beta" ] || { echo "leakcheck: bad whole restore sub/b.txt" >&2; exit 1; }

run_ls restore "$DEST" "$S1" "sub/b.txt" "$T/out/single"
[ "$(cat "$T/out/single/sub/b.txt")" = "beta" ] || { echo "leakcheck: bad single-file restore" >&2; exit 1; }
[ ! -e "$T/out/single/a.txt" ] || { echo "leakcheck: single-file restore leaked siblings" >&2; exit 1; }

run_ls restore "$DEST" "$S2" "sub" "$T/out/subdir"
[ "$(cat "$T/out/subdir/sub/b.txt")" = "beta" ] || { echo "leakcheck: bad subdirectory restore" >&2; exit 1; }
[ ! -e "$T/out/subdir/a.txt" ] || { echo "leakcheck: subdirectory restore leaked sibling" >&2; exit 1; }

run_ls prune --strategy "1:1 30:7 365:30" --dry-run "$DEST"
[ ! -s "$OUT" ] || { echo "leakcheck: strategy prune unexpected output" >&2; exit 1; }
run_ls prune --keep 1 "$DEST"
[ ! -e "$T/dest/$S1" ] || { echo "leakcheck: prune did not delete old snapshot" >&2; exit 1; }
[ -d "$T/dest/$S2" ] || { echo "leakcheck: prune deleted newest snapshot" >&2; exit 1; }

ARCDEST="user1@127.0.0.1:$T/arcdest"
run_ls backup --archive "$T/src" "$ARCDEST"
run_ls list "$ARCDEST"
ARCSNAP=$(cat "$OUT")
run_ls verify "$ARCDEST" "$ARCSNAP"
grep -q "snapshot $ARCSNAP: OK" "$OUT" || { echo "leakcheck: archive verify failed" >&2; exit 1; }
run_ls list "$ARCDEST" "$ARCSNAP"
grep -qx 'a.txt' "$OUT" || { echo "leakcheck: archive list failed" >&2; exit 1; }
run_ls restore "$ARCDEST" "$ARCSNAP" "$T/out/arcwhole"
[ "$(cat "$T/out/arcwhole/a.txt")" = "alpha changed" ] || { echo "leakcheck: archive whole restore failed" >&2; exit 1; }
run_ls restore "$ARCDEST" "$ARCSNAP" "sub/b.txt" "$T/out/arcsingle"
[ "$(cat "$T/out/arcsingle/sub/b.txt")" = "beta" ] || { echo "leakcheck: archive member restore failed" >&2; exit 1; }

run_ls export-tar "$DEST" "$S2" "$T/out/export.tar"
tar -tf "$T/out/export.tar" | grep -qx 'a.txt' || { echo "leakcheck: export-tar failed" >&2; exit 1; }
mkdir -p "$T/out/exp"
tar -xf "$T/out/export.tar" -C "$T/out/exp"
[ "$(cat "$T/out/exp/a.txt")" = "alpha changed" ] || { echo "leakcheck: export-tar content failed" >&2; exit 1; }

run_ls rename "$DEST" "$S2" "kept-snap"
[ -d "$T/dest/kept-snap" ] || { echo "leakcheck: rename failed" >&2; exit 1; }
run_ls delete "$DEST" "kept-snap" --force
[ ! -e "$T/dest/kept-snap" ] || { echo "leakcheck: delete failed" >&2; exit 1; }

echo "leakcheck: OK"
