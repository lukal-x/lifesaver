#!/bin/sh
# Functional end-to-end suite against a local sshd + sftp-server.
set -eu
export PYTHONDONTWRITEBYTECODE=1

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BIN=${BIN:-$ROOT/build/lifesaver}
[ -x "$BIN" ] || { echo "test: binary not found: $BIN" >&2; exit 2; }

SSHD=$(command -v sshd 2>/dev/null || true)
if [ -z "$SSHD" ]; then
    for p in /usr/sbin/sshd /usr/local/sbin/sshd /sbin/sshd; do
        [ -x "$p" ] && SSHD=$p && break
    done
fi
[ -n "$SSHD" ] || { echo "test: sshd not found" >&2; exit 2; }

SFTPSERVER=""
for p in /usr/lib/openssh/sftp-server /usr/libexec/openssh/sftp-server \
         /usr/libexec/sftp-server /usr/lib/ssh/sftp-server; do
    [ -x "$p" ] && SFTPSERVER=$p && break
done
[ -n "$SFTPSERVER" ] || { echo "test: sftp-server not found" >&2; exit 2; }

for c in ssh-keygen ssh-agent ssh-add rsync ssh python3 setsid; do
    command -v "$c" >/dev/null 2>&1 || {
        echo "test: $c not found" >&2; exit 2;
    }
done

T=$(mktemp -d "${TMPDIR:-/tmp}/lifesaver-test.XXXXXX")
SSHD_PID=""
AGENT_PID=""
cleanup() {
    [ -n "$SSHD_PID" ] && kill "$SSHD_PID" 2>/dev/null || true
    [ -n "$AGENT_PID" ] && kill "$AGENT_PID" 2>/dev/null || true
    rm -rf "$T"
}
trap cleanup EXIT HUP INT TERM

fail() {
    echo "test: FAIL: $*" >&2
    exit 1
}

PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')

mkdir -p "$T/home/.ssh" "$T/sshd" "$T/src/sub/deep" "$T/src/empty" "$T/out"
ssh-keygen -q -t ed25519 -N '' -f "$T/sshd/hostkey"
ssh-keygen -q -t ed25519 -N '' -f "$T/id"
cp "$T/id.pub" "$T/sshd/authorized_keys"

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
DEST="user1@127.0.0.1:$T/dest"

run_ok() {
    : > "$OUT"
    : > "$ERR"
    if ! LIFESAVER_SSH_PORT="$PORT" HOME="$T/home" \
         SSH_AUTH_SOCK="${SSH_AUTH_SOCK:-}" \
         "$BIN" "$@" >"$OUT" 2>"$ERR"; then
        cat "$OUT" "$ERR" >&2
        fail "command failed: lifesaver $*"
    fi
}

run_fail() {
    : > "$OUT"
    : > "$ERR"
    if LIFESAVER_SSH_PORT="$PORT" HOME="$T/home" \
       SSH_AUTH_SOCK="${SSH_AUTH_SOCK:-}" \
       "$BIN" "$@" >"$OUT" 2>"$ERR"; then
        cat "$OUT" "$ERR" >&2
        fail "command unexpectedly succeeded: lifesaver $*"
    fi
}

validate_bag() {
    python3 - "$ROOT" "$1" <<'PY'
import sys, importlib.metadata
_orig = importlib.metadata.version
def _v(n):
    try:
        return _orig(n)
    except Exception:
        return '0.0.dev0'
importlib.metadata.version = _v
sys.path.insert(0, sys.argv[1] + '/vendor/bagit')
import bagit
b = bagit.Bag(sys.argv[2])
if not b.is_valid():
    raise SystemExit('bag is not valid: ' + sys.argv[2])
PY
}

# --- Source tree: nested dirs, empty dir, perms, mtimes ---
printf 'alpha\n' > "$T/src/a.txt"
printf 'old change\n' > "$T/src/change.txt"
printf 'delete me\n' > "$T/src/delete.txt"
printf 'beta\n' > "$T/src/sub/b.txt"
printf 'gamma\n' > "$T/src/sub/deep/c.txt"
chmod 640 "$T/src/a.txt"
chmod 644 "$T/src/change.txt"
chmod 644 "$T/src/delete.txt"
chmod 600 "$T/src/sub/b.txt"
chmod 644 "$T/src/sub/deep/c.txt"
chmod 750 "$T/src/sub"
chmod 755 "$T/src/sub/deep"
chmod 700 "$T/src/empty"
touch -d '2020-01-02 03:04:05 UTC' "$T/src/a.txt"
touch -d '2020-02-03 04:05:06 UTC' "$T/src/change.txt"
touch -d '2020-03-04 05:06:07 UTC' "$T/src/delete.txt"
touch -d '2020-04-05 06:07:08 UTC' "$T/src/sub/b.txt"
touch -d '2020-05-06 07:08:09 UTC' "$T/src/sub/deep/c.txt"
touch -d '2019-06-07 08:09:10 UTC' "$T/src/sub"
touch -d '2019-07-08 09:10:11 UTC' "$T/src/sub/deep"
touch -d '2019-08-09 10:11:12 UTC' "$T/src/empty"
cp -a "$T/src" "$T/expect1"

# --- First backup ---
run_ok backup "$T/src" "$DEST"
grep -q '5 files, 5 transferred, 0 hardlinked' "$ERR" || fail "first backup counts: $(cat "$ERR")"
run_ok list "$DEST"
[ "$(wc -l < "$OUT" | tr -d ' ')" = "1" ] || fail "expected one snapshot"
S1=$(cat "$OUT")
[ -d "$T/dest/$S1/data/empty" ] || fail "empty dir missing in snapshot 1"
[ -d "$T/dest/$S1/data/sub/deep" ] || fail "nested dir missing in snapshot 1"
validate_bag "$T/dest/$S1"
[ -z "$(ls -a "$T/dest" | grep '^\.tmp-' || true)" ] || fail "temp dir left after backup 1"

# --- Second backup: change one, add one, delete one ---
sleep 1
printf 'changed content here\n' > "$T/src/change.txt"
rm "$T/src/delete.txt"
printf 'brand new\n' > "$T/src/new.txt"
run_ok backup "$T/src" "$DEST"
grep -q '5 files, 2 transferred, 3 hardlinked' "$ERR" || fail "second backup counts: $(cat "$ERR")"
run_ok list "$DEST"
[ "$(wc -l < "$OUT" | tr -d ' ')" = "2" ] || fail "expected two snapshots"
S2=$(sed -n '1p' "$OUT")
LISTED_S1=$(sed -n '2p' "$OUT")
MAX=$(ls "$T/dest" | sort | tail -n 1)
MIN=$(ls "$T/dest" | sort | head -n 1)
[ "$S2" = "$MAX" ] && [ "$LISTED_S1" = "$MIN" ] || fail "snapshots not newest first: $OUT"
[ -z "$(ls -a "$T/dest" | grep '^\.tmp-' || true)" ] || fail "temp dir left after backup 2"
validate_bag "$T/dest/$S2"

# --- Diff two snapshots and source vs snapshot ---
run_ok diff "$DEST" "$S1" "$S2"
EXPECT_DIFF=$(printf 'changed  change.txt\nremoved  delete.txt\nadded    new.txt')
[ "$(cat "$OUT")" = "$EXPECT_DIFF" ] || fail "diff S1 S2: $(cat "$OUT")"
run_ok diff "$DEST" "$S2" "$S1"
EXPECT_DIFFR=$(printf 'changed  change.txt\nadded    delete.txt\nremoved  new.txt')
[ "$(cat "$OUT")" = "$EXPECT_DIFFR" ] || fail "diff S2 S1: $(cat "$OUT")"
run_ok diff "$DEST" "$S1" "$S1"
[ -z "$(cat "$OUT")" ] || fail "diff identical snapshots not empty: $(cat "$OUT")"
run_ok diff "$T/src" "$DEST" "$S2"
[ -z "$(cat "$OUT")" ] || fail "source diff against matching snapshot: $(cat "$OUT")"

# --- Dry-run shows changes without writing ---
BEFORE=$(ls -a "$T/dest" | sort)
run_ok backup --dry-run "$T/src" "$DEST"
grep -q '^hardlink  a.txt$' "$OUT" || fail "dry-run missing hardlink a.txt: $(cat "$OUT")"
grep -q '^hardlink  sub/b.txt$' "$OUT" || fail "dry-run missing hardlink sub/b.txt: $(cat "$OUT")"
if grep -q '^transfer  ' "$OUT"; then fail "dry-run showed unexpected transfer: $(cat "$OUT")"; fi
if grep -q '^delete ' "$OUT"; then fail "dry-run showed unexpected delete: $(cat "$OUT")"; fi
[ "$BEFORE" = "$(ls -a "$T/dest" | sort)" ] || fail "dry-run changed destination"

NEWDEST="user1@127.0.0.1:$T/drynew"
run_ok backup --dry-run "$T/src" "$NEWDEST"
grep -q '^transfer  a.txt$' "$OUT" || fail "dry-run new dest missing transfer a.txt: $(cat "$OUT")"
grep -q '^transfer  sub/b.txt$' "$OUT" || fail "dry-run new dest missing transfer sub/b.txt: $(cat "$OUT")"
[ ! -e "$T/drynew" ] || fail "dry-run created destination base"

sleep 1
printf 'dry run changed\n' > "$T/src/a.txt"
rm "$T/src/new.txt"
printf 'dry added\n' > "$T/src/drynew.txt"
BEFORE=$(ls -a "$T/dest" | sort)
run_ok backup --dry-run "$T/src" "$DEST"
grep -q '^transfer  a.txt$' "$OUT" || fail "dry-run missing transfer a.txt: $(cat "$OUT")"
grep -q '^transfer  drynew.txt$' "$OUT" || fail "dry-run missing transfer drynew.txt: $(cat "$OUT")"
grep -q '^delete    new.txt$' "$OUT" || fail "dry-run missing delete new.txt: $(cat "$OUT")"
grep -q '^hardlink  sub/b.txt$' "$OUT" || fail "dry-run missing hardlink sub/b.txt: $(cat "$OUT")"
[ "$BEFORE" = "$(ls -a "$T/dest" | sort)" ] || fail "dry-run after edit changed destination"

run_ok diff "$T/src" "$DEST" "$S2"
EXPECT_SRCDIFF=$(printf 'changed  a.txt\nadded    drynew.txt\nremoved  new.txt')
[ "$(cat "$OUT")" = "$EXPECT_SRCDIFF" ] || fail "source diff after edits: $(cat "$OUT")"

# --- Hardlinks, changed-only upload, deletions ---
[ "$(stat -c '%i' "$T/dest/$S1/data/a.txt")" = "$(stat -c '%i' "$T/dest/$S2/data/a.txt")" ] || fail "a.txt not hardlinked"
[ "$(stat -c '%i' "$T/dest/$S1/data/sub/b.txt")" = "$(stat -c '%i' "$T/dest/$S2/data/sub/b.txt")" ] || fail "sub/b.txt not hardlinked"
[ "$(stat -c '%i' "$T/dest/$S1/data/sub/deep/c.txt")" = "$(stat -c '%i' "$T/dest/$S2/data/sub/deep/c.txt")" ] || fail "sub/deep/c.txt not hardlinked"
[ "$(stat -c '%h' "$T/dest/$S2/data/a.txt")" -ge 2 ] || fail "hardlink count not >= 2"
[ "$(stat -c '%i' "$T/dest/$S1/data/change.txt")" != "$(stat -c '%i' "$T/dest/$S2/data/change.txt")" ] || fail "changed file reused inode"
[ -f "$T/dest/$S1/data/delete.txt" ] || fail "delete.txt missing from snapshot 1"
[ ! -e "$T/dest/$S2/data/delete.txt" ] || fail "deletion did not propagate"
[ "$(cat "$T/dest/$S2/data/change.txt")" = "changed content here" ] || fail "changed content wrong"
[ "$(cat "$T/dest/$S2/data/new.txt")" = "brand new" ] || fail "new file content wrong"
[ -d "$T/dest/$S2/data/empty" ] || fail "empty dir missing in snapshot 2"
[ "$(stat -c '%a' "$T/dest/$S2/data/sub")" = "750" ] || fail "dir mode not preserved in snapshot"
[ "$(stat -c '%a' "$T/dest/$S2/data/empty")" = "700" ] || fail "empty dir mode not preserved in snapshot"
[ "$(stat -c '%Y' "$T/dest/$S2/data/sub")" = "$(stat -c '%Y' "$T/src/sub")" ] || fail "dir mtime not preserved in snapshot"

# --- List contents ---
run_ok list "$DEST" "$S1"
EXPECT1=$(printf '%s\n%s\n%s\n%s\n%s' 'a.txt' 'change.txt' 'delete.txt' 'sub/b.txt' 'sub/deep/c.txt')
[ "$(cat "$OUT")" = "$EXPECT1" ] || fail "snapshot 1 listing: $(cat "$OUT")"
run_ok list "$DEST" "$S2"
EXPECT2=$(printf '%s\n%s\n%s\n%s\n%s' 'a.txt' 'change.txt' 'new.txt' 'sub/b.txt' 'sub/deep/c.txt')
[ "$(cat "$OUT")" = "$EXPECT2" ] || fail "snapshot 2 listing: $(cat "$OUT")"

# --- Whole restore of snapshot 1 ---
run_ok restore "$DEST" "$S1" "$T/out/whole"
diff -r "$T/expect1" "$T/out/whole" >/dev/null || fail "whole restore differs from source"
[ -d "$T/out/whole/empty" ] || fail "empty dir missing after whole restore"
[ "$(stat -c '%a' "$T/out/whole/a.txt")" = "640" ] || fail "a.txt mode not preserved"
[ "$(stat -c '%Y' "$T/out/whole/a.txt")" = "$(stat -c '%Y' "$T/expect1/a.txt")" ] || fail "a.txt mtime not preserved"
[ "$(stat -c '%a' "$T/out/whole/sub/b.txt")" = "600" ] || fail "sub/b.txt mode not preserved"
[ "$(stat -c '%Y' "$T/out/whole/sub/b.txt")" = "$(stat -c '%Y' "$T/expect1/sub/b.txt")" ] || fail "sub/b.txt mtime not preserved"
[ "$(stat -c '%a' "$T/out/whole/sub")" = "750" ] || fail "restored dir mode not preserved"
[ "$(stat -c '%Y' "$T/out/whole/sub")" = "$(stat -c '%Y' "$T/expect1/sub")" ] || fail "restored dir mtime not preserved"
[ "$(stat -c '%a' "$T/out/whole/empty")" = "700" ] || fail "restored empty dir mode not preserved"
[ "$(stat -c '%Y' "$T/out/whole/empty")" = "$(stat -c '%Y' "$T/expect1/empty")" ] || fail "restored empty dir mtime not preserved"

# --- Whole restore of snapshot 2 ---
run_ok restore "$DEST" "$S2" "$T/out/whole2"
[ "$(cat "$T/out/whole2/change.txt")" = "changed content here" ] || fail "restored changed file wrong"
[ "$(cat "$T/out/whole2/new.txt")" = "brand new" ] || fail "restored new file wrong"
[ ! -e "$T/out/whole2/delete.txt" ] || fail "deleted file restored from snapshot 2"

# --- Single file restore ---
run_ok restore "$DEST" "$S1" "sub/b.txt" "$T/out/single"
[ "$(cat "$T/out/single/sub/b.txt")" = "beta" ] || fail "single file restore content wrong"
[ "$(stat -c '%a' "$T/out/single/sub/b.txt")" = "600" ] || fail "single file restore mode wrong"
[ "$(stat -c '%Y' "$T/out/single/sub/b.txt")" = "$(stat -c '%Y' "$T/expect1/sub/b.txt")" ] || fail "single file restore mtime wrong"
[ ! -e "$T/out/single/a.txt" ] || fail "single file restore copied siblings"
[ ! -e "$T/out/single/sub/deep" ] || fail "single file restore copied deep dir"

# --- Single subdirectory restore ---
run_ok restore "$DEST" "$S1" "sub" "$T/out/subdir"
diff -r "$T/expect1/sub" "$T/out/subdir/sub" >/dev/null || fail "subdir restore differs from source"
[ ! -e "$T/out/subdir/a.txt" ] || fail "subdir restore copied sibling file"
[ "$(stat -c '%a' "$T/out/subdir/sub")" = "750" ] || fail "subdir restore mode wrong"
[ "$(stat -c '%Y' "$T/out/subdir/sub")" = "$(stat -c '%Y' "$T/expect1/sub")" ] || fail "subdir restore mtime wrong"

# --- Symlink backup and restore ---
mkdir -p "$T/symsrc"
printf 'target data\n' > "$T/symsrc/file.txt"
ln -s file.txt "$T/symsrc/link.txt"
run_ok backup "$T/symsrc" "$DEST"
run_ok list "$DEST"
S3=$(sed -n '1p' "$OUT")
validate_bag "$T/dest/$S3"
[ -L "$T/dest/$S3/data/link.txt" ] || fail "symlink not stored as symlink"
[ "$(readlink "$T/dest/$S3/data/link.txt")" = "file.txt" ] || fail "symlink target wrong in snapshot"
run_ok list "$DEST" "$S3"
EXPECT3=$(printf '%s\n%s' 'file.txt' 'link.txt')
[ "$(cat "$OUT")" = "$EXPECT3" ] || fail "symlink snapshot listing: $(cat "$OUT")"
run_ok restore "$DEST" "$S3" "$T/out/symwhole"
[ -L "$T/out/symwhole/link.txt" ] || fail "symlink not restored as symlink"
[ "$(readlink "$T/out/symwhole/link.txt")" = "file.txt" ] || fail "restored symlink target wrong"
[ "$(cat "$T/out/symwhole/link.txt")" = "target data" ] || fail "restored symlink content wrong"
run_ok restore "$DEST" "$S3" "link.txt" "$T/out/symsingle"
[ -L "$T/out/symsingle/link.txt" ] || fail "single symlink not restored as symlink"
[ "$(readlink "$T/out/symsingle/link.txt")" = "file.txt" ] || fail "single symlink target wrong"

# --- Verify snapshot ---
run_ok verify "$DEST" "$S1"
case "$(cat "$OUT")" in
    *"snapshot $S1: OK"*) ;;
    *) fail "verify S1 output: $(cat "$OUT")" ;;
esac
run_ok verify "$DEST" "$S2"
run_ok verify "$DEST" "$S3"

CDEST="user1@127.0.0.1:$T/corrupt"
mkdir -p "$T/corrupt"
cp -a "$T/dest/$S1" "$T/corrupt/$S1"
run_ok verify "$CDEST" "$S1"

# payload checksum mismatch
printf 'x' >> "$T/corrupt/$S1/data/a.txt"
run_fail verify "$CDEST" "$S1"
grep -qi 'checksum mismatch' "$ERR" || fail "verify mismatch error: $(cat "$ERR")"
rm -rf "$T/corrupt/$S1"
cp -a "$T/dest/$S1" "$T/corrupt/$S1"

# missing payload file
rm "$T/corrupt/$S1/data/a.txt"
run_fail verify "$CDEST" "$S1"
grep -qi 'missing file' "$ERR" || fail "verify missing error: $(cat "$ERR")"
rm -rf "$T/corrupt/$S1"
cp -a "$T/dest/$S1" "$T/corrupt/$S1"

# extra payload file
printf 'extra\n' > "$T/corrupt/$S1/data/extra.txt"
run_fail verify "$CDEST" "$S1"
grep -qi 'extra file' "$ERR" || fail "verify extra error: $(cat "$ERR")"
rm -rf "$T/corrupt/$S1"
cp -a "$T/dest/$S1" "$T/corrupt/$S1"

# bad oxum
sed -i 's/^Payload-Oxum: .*/Payload-Oxum: 999.999/' "$T/corrupt/$S1/bag-info.txt"
run_fail verify "$CDEST" "$S1"
grep -qi 'Payload-Oxum validation failed' "$ERR" || fail "verify oxum error: $(cat "$ERR")"
rm -rf "$T/corrupt/$S1"
cp -a "$T/dest/$S1" "$T/corrupt/$S1"

# tagmanifest checksum mismatch
printf 'X' >> "$T/corrupt/$S1/bagit.txt"
run_fail verify "$CDEST" "$S1"
grep -qi 'checksum mismatch: bagit.txt' "$ERR" || fail "verify tagmanifest error: $(cat "$ERR")"

run_fail verify "$DEST" "1999-01-01_000000"
grep -qi 'snapshot not found' "$ERR" || fail "verify missing snapshot error: $(cat "$ERR")"
run_fail diff "$DEST" "$S1" "1999-01-01_000000"
grep -qi 'cannot read\|not found' "$ERR" || fail "diff missing snapshot error: $(cat "$ERR")"

# --- Failure: missing snapshot ---
run_fail restore "$DEST" "1999-01-01_000000" "$T/out/missing"
grep -qi 'snapshot not found' "$ERR" || fail "missing snapshot error: $(cat "$ERR")"
[ ! -e "$T/out/missing" ] || fail "missing snapshot created local dir"
run_fail list "$DEST" "1999-01-01_000000"

# --- Failure: bad host key ---
mkdir -p "$T/badhome/.ssh"
ssh-keygen -q -t ed25519 -N '' -f "$T/wrongkey"
WRONG=$(awk '{print $1 " " $2}' "$T/wrongkey.pub")
printf '[127.0.0.1]:%s %s\n' "$PORT" "$WRONG" > "$T/badhome/.ssh/known_hosts"
if LIFESAVER_SSH_PORT="$PORT" HOME="$T/badhome" \
   SSH_AUTH_SOCK="${SSH_AUTH_SOCK:-}" \
   "$BIN" list "$DEST" >"$OUT" 2>"$ERR"; then
    fail "bad host key was accepted"
fi
grep -qi 'host key mismatch' "$ERR" || fail "bad host key error: $(cat "$ERR")"

# --- Failure: failed backup leaves no temp/partial snapshot ---
mkdir -p "$T/failsrc"
printf 'ok\n' > "$T/failsrc/f.txt"
ln -s missing-target "$T/failsrc/dangling.txt"
BEFORE=$(ls -a "$T/dest" | sort)
run_fail backup "$T/failsrc" "$DEST"
AFTER=$(ls -a "$T/dest" | sort)
[ "$BEFORE" = "$AFTER" ] || fail "failed backup changed destination"
[ -z "$(printf '%s\n' "$AFTER" | grep '^\.tmp-' || true)" ] || fail "failed backup left temp dir"

# --- Prune: keep last N snapshots ---
BEFORE_INODE=$(stat -c '%i' "$T/dest/$S2/data/a.txt")
run_ok prune "$DEST" --keep 2 --dry-run
grep -q "would delete $S1" "$OUT" || fail "prune dry-run listing: $(cat "$OUT")"
[ -d "$T/dest/$S1" ] || fail "prune dry-run deleted $S1"
[ "$(ls "$T/dest" | wc -l | tr -d ' ')" = "3" ] || fail "prune dry-run changed dest"

run_ok prune "$DEST" --keep 2
grep -q "deleted $S1" "$OUT" || fail "prune output: $(cat "$OUT")"
[ ! -e "$T/dest/$S1" ] || fail "prune did not delete oldest $S1"
[ -f "$T/dest/$S2/data/a.txt" ] || fail "prune damaged remaining snapshot $S2"
[ "$(stat -c '%i' "$T/dest/$S2/data/a.txt")" = "$BEFORE_INODE" ] || fail "prune changed remaining inode"
validate_bag "$T/dest/$S2"
run_ok verify "$DEST" "$S2"
grep -q "snapshot $S2: OK" "$OUT" || fail "verify after prune failed: $(cat "$OUT")"
run_ok list "$DEST"
[ "$(printf '%s\n%s' "$S3" "$S2")" = "$(cat "$OUT")" ] || fail "prune kept wrong snapshots: $(cat "$OUT")"

run_ok prune "$DEST" --keep 0
[ ! -e "$T/dest/$S2" ] || fail "prune --keep 0 did not delete older $S2"
[ -d "$T/dest/$S3" ] || fail "prune --keep 0 deleted newest $S3"
run_ok list "$DEST"
[ "$(cat "$OUT")" = "$S3" ] || fail "prune --keep 0 kept wrong snapshot: $(cat "$OUT")"
run_ok prune "$DEST" --keep 5
[ "$(cat "$OUT")" = "" ] || fail "prune with keep > count printed: $(cat "$OUT")"
[ -d "$T/dest/$S3" ] || fail "prune keep 5 removed newest"

# --- Prune with age-based strategy buckets ---
mkdate() {
    python3 -c 'import datetime,sys; d=datetime.datetime.now()-datetime.timedelta(days=float(sys.argv[1])); print(d.strftime("%Y-%m-%d_%H%M%S"))' "$1"
}
D_OLD200=$(mkdate 200)
D_150=$(mkdate 150)
D_140=$(mkdate 140)
D_20=$(mkdate 20)
D_18=$(mkdate 18)
D_2=$(mkdate 2)
for dn in "$D_OLD200" "$D_150" "$D_140" "$D_20" "$D_18" "$D_2"; do
    cp -a "$T/dest/$S3" "$T/dest/$dn"
done

run_ok prune "$DEST" --strategy "1:1 10:5 100:30" --dry-run
EXPECT_STRAT=$(printf 'would delete %s\nwould delete %s' "$D_140" "$D_18")
[ "$(cat "$OUT")" = "$EXPECT_STRAT" ] || fail "strategy dry-run listing: $(cat "$OUT")"
[ -d "$T/dest/$D_140" ] && [ -d "$T/dest/$D_18" ] || fail "strategy dry-run deleted snapshots"

run_ok prune "$DEST" --strategy "1:1 10:5 100:30"
EXPECT_STRAT_DEL=$(printf 'deleted %s\ndeleted %s' "$D_140" "$D_18")
[ "$(cat "$OUT")" = "$EXPECT_STRAT_DEL" ] || fail "strategy prune output: $(cat "$OUT")"
[ ! -e "$T/dest/$D_140" ] || fail "strategy prune kept $D_140"
[ ! -e "$T/dest/$D_18" ] || fail "strategy prune kept $D_18"
for dn in "$D_OLD200" "$D_150" "$D_20" "$D_2" "$S3"; do
    [ -d "$T/dest/$dn" ] || fail "strategy prune deleted kept snapshot $dn"
done
run_ok verify "$DEST" "$D_150"
grep -q "snapshot $D_150: OK" "$OUT" || fail "verify after strategy prune failed: $(cat "$OUT")"

run_ok prune "$DEST" --strategy "0:0"
EXPECT_STRAT0=$(printf 'deleted %s\ndeleted %s\ndeleted %s' "$D_150" "$D_20" "$D_2")
[ "$(cat "$OUT")" = "$EXPECT_STRAT0" ] || fail "strategy 0:0 output: $(cat "$OUT")"
[ -d "$T/dest/$D_OLD200" ] || fail "strategy 0:0 deleted oldest"
[ -d "$T/dest/$S3" ] || fail "strategy 0:0 deleted newest"
[ ! -e "$T/dest/$D_150" ] && [ ! -e "$T/dest/$D_20" ] && [ ! -e "$T/dest/$D_2" ] || fail "strategy 0:0 kept middle snapshots"
run_fail prune "$DEST" --strategy "bad"
grep -qi 'invalid retention strategy' "$ERR" || fail "bad strategy error: $(cat "$ERR")"

# --- Per-destination lock ---
LOCKDEST="user1@127.0.0.1:$T/lockdest"
mkdir -p "$T/lockdest"
printf '%s' "$$" > "$T/lockdest/.lifesaver.lock"
run_fail backup "$T/src" "$LOCKDEST"
grep -qi 'lockfile .*exists and so does its process' "$ERR" || fail "live lock error: $(cat "$ERR")"
[ -f "$T/lockdest/.lifesaver.lock" ] || fail "live lockfile was removed"
[ "$(cat "$T/lockdest/.lifesaver.lock")" = "$$" ] || fail "live lockfile changed"
rm -f "$T/lockdest/.lifesaver.lock"

DEAD=$(sh -c 'echo $$')
printf '%s' "$DEAD" > "$T/lockdest/.lifesaver.lock"
run_ok backup "$T/src" "$LOCKDEST"
grep -qi 'removing stale lockfile' "$ERR" || fail "stale lock not detected: $(cat "$ERR")"
[ ! -e "$T/lockdest/.lifesaver.lock" ] || fail "lockfile left after stale recovery"
run_ok list "$LOCKDEST"
[ "$(wc -l < "$OUT" | tr -d ' ')" = "1" ] || fail "stale lock backup snapshot count"
validate_bag "$T/lockdest/$(cat "$OUT")"

mkdir -p "$T/locksrc"
python3 - "$T/locksrc" <<'PY'
import os, sys
root = sys.argv[1]
for i in range(500):
    d = os.path.join(root, "d%02d" % (i % 10))
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "f%03d.txt" % i), "w") as f:
        f.write("payload %d\n" % i)
PY
LOCKDEST2="user1@127.0.0.1:$T/lockdest2"
LIFESAVER_SSH_PORT="$PORT" HOME="$T/home" \
    SSH_AUTH_SOCK="${SSH_AUTH_SOCK:-}" \
    "$BIN" backup "$T/locksrc" "$LOCKDEST2" >"$T/bg.out" 2>"$T/bg.err" &
BG=$!
seen=0
i=0
while [ "$i" -lt 500 ]; do
    if [ -f "$T/lockdest2/.lifesaver.lock" ]; then seen=1; break; fi
    kill -0 "$BG" 2>/dev/null || break
    sleep 0.02
    i=$((i + 1))
done
if [ "$seen" != "1" ]; then
    wait "$BG" || true
    fail "did not observe lockfile during running backup: $(cat "$T/bg.err" 2>/dev/null)"
fi
run_fail backup "$T/locksrc" "$LOCKDEST2"
grep -qi 'lockfile .*exists and so does its process' "$ERR" || fail "concurrent backup error: $(cat "$ERR")"
wait "$BG" || { cat "$T/bg.out" "$T/bg.err" >&2; fail "background backup failed"; }
[ ! -e "$T/lockdest2/.lifesaver.lock" ] || fail "lockfile left after backup"
run_ok list "$LOCKDEST2"
[ "$(wc -l < "$OUT" | tr -d ' ')" = "1" ] || fail "concurrent backup snapshot count"
validate_bag "$T/lockdest2/$(cat "$OUT")"

# --- Stale temp cleanup preserves published snapshots ---
STALEDEST="user1@127.0.0.1:$T/staledest"
run_ok backup "$T/src" "$STALEDEST"
run_ok list "$STALEDEST"
KEPT_SNAP=$(cat "$OUT")
mkdir -p "$T/staledest/.tmp-2000-01-01_000000-99999/data/sub"
printf 'junk\n' > "$T/staledest/.tmp-2000-01-01_000000-99999/data/sub/junk.txt"
printf 'stale\n' > "$T/staledest/.tmp-2000-01-01_000000-99999/bagit.txt"
touch "$T/staledest/.tmp-orphan-file"
run_ok backup "$T/src" "$STALEDEST"
grep -qi 'removing stale temporary' "$ERR" || fail "stale temp cleanup not logged: $(cat "$ERR")"
[ ! -e "$T/staledest/.tmp-2000-01-01_000000-99999" ] || fail "stale temp dir left"
[ ! -e "$T/staledest/.tmp-orphan-file" ] || fail "stale temp file left"
[ -d "$T/staledest/$KEPT_SNAP" ] || fail "stale cleanup removed published snapshot"
validate_bag "$T/staledest/$KEPT_SNAP"
[ -z "$(ls -a "$T/staledest" | grep '^\.tmp-' || true)" ] || fail "temp left after stale cleanup"

# --- Killed backup: stale lock + temp recovered on next run ---
INTDEST="user1@127.0.0.1:$T/intdest"
LIFESAVER_SSH_PORT="$PORT" HOME="$T/home" \
    SSH_AUTH_SOCK="${SSH_AUTH_SOCK:-}" \
    setsid "$BIN" backup "$T/locksrc" "$INTDEST" >"$T/int.out" 2>"$T/int.err" &
INT_BG=$!
seen=0
i=0
while [ "$i" -lt 500 ]; do
    if [ -f "$T/intdest/.lifesaver.lock" ] &&
       ls -d "$T/intdest"/.tmp-* >/dev/null 2>&1; then
        seen=1
        break
    fi
    kill -0 "$INT_BG" 2>/dev/null || break
    sleep 0.02
    i=$((i + 1))
done
if [ "$seen" != "1" ]; then
    kill -9 "-$INT_BG" 2>/dev/null || true
    wait "$INT_BG" 2>/dev/null || true
    fail "did not observe lock+temp during running backup: $(cat "$T/int.err" 2>/dev/null)"
fi
kill -9 "-$INT_BG" 2>/dev/null || true
wait "$INT_BG" 2>/dev/null || true
[ -f "$T/intdest/.lifesaver.lock" ] || fail "expected stale lock after kill"
ls -d "$T/intdest"/.tmp-* >/dev/null 2>&1 || fail "expected stale temp after kill"
run_ok backup "$T/locksrc" "$INTDEST"
grep -qi 'removing stale lockfile' "$ERR" || fail "stale lock recovery missing: $(cat "$ERR")"
grep -qi 'resuming incomplete backup' "$ERR" || fail "resume recovery notice missing: $(cat "$ERR")"
[ ! -e "$T/intdest/.lifesaver.lock" ] || fail "lock left after interrupted recovery"
[ -z "$(ls -a "$T/intdest" | grep '^\.tmp-' || true)" ] || fail "stale temp left after recovery"
run_ok list "$INTDEST"
[ "$(wc -l < "$OUT" | tr -d ' ')" = "1" ] || fail "interrupted recovery snapshot count"
validate_bag "$T/intdest/$(cat "$OUT")"

# --- Exclude patterns and exclude-from file ---
mkdir -p "$T/exsrc/cache" "$T/exsrc/sub"
printf 'keep\n' > "$T/exsrc/keep.txt"
printf 'skip log\n' > "$T/exsrc/skip.log"
printf 'drop tmp\n' > "$T/exsrc/drop.tmp"
printf 'cache\n' > "$T/exsrc/cache/c.txt"
printf 'secret\n' > "$T/exsrc/secret.key"
printf 'keep sub\n' > "$T/exsrc/sub/keep2.txt"
printf 'drop sub\n' > "$T/exsrc/sub/drop2.tmp"
printf '*.tmp\nsecret.key\n' > "$T/excludes.txt"
EXDEST="user1@127.0.0.1:$T/exdest"
run_ok backup --dry-run --exclude=cache --exclude='*.log' --exclude-from="$T/excludes.txt" "$T/exsrc" "$EXDEST"
grep -q '^transfer  keep.txt$' "$OUT" || fail "exclude dry-run missing keep.txt: $(cat "$OUT")"
grep -q '^transfer  sub/keep2.txt$' "$OUT" || fail "exclude dry-run missing sub/keep2.txt: $(cat "$OUT")"
if grep -Eq 'skip\.log|drop\.tmp|drop2\.tmp|secret\.key|cache/' "$OUT"; then
    fail "exclude dry-run listed excluded file: $(cat "$OUT")"
fi
[ ! -e "$T/exdest" ] || fail "dry-run with excludes created destination"

run_ok backup --exclude cache --exclude '*.log' --exclude-from "$T/excludes.txt" "$T/exsrc" "$EXDEST"
run_ok list "$EXDEST"
EXSNAP=$(cat "$OUT")
run_ok list "$EXDEST" "$EXSNAP"
EXPECT_EX=$(printf '%s\n%s' 'keep.txt' 'sub/keep2.txt')
[ "$(cat "$OUT")" = "$EXPECT_EX" ] || fail "exclude snapshot listing: $(cat "$OUT")"
[ -f "$T/exdest/$EXSNAP/data/keep.txt" ] || fail "excluded backup missing keep.txt"
[ -f "$T/exdest/$EXSNAP/data/sub/keep2.txt" ] || fail "excluded backup missing sub/keep2.txt"
[ ! -e "$T/exdest/$EXSNAP/data/skip.log" ] || fail "exclude pattern did not exclude skip.log"
[ ! -e "$T/exdest/$EXSNAP/data/drop.tmp" ] || fail "exclude-from did not exclude drop.tmp"
[ ! -e "$T/exdest/$EXSNAP/data/sub/drop2.tmp" ] || fail "exclude-from did not exclude sub/drop2.tmp"
[ ! -e "$T/exdest/$EXSNAP/data/secret.key" ] || fail "exclude-from did not exclude secret.key"
[ ! -e "$T/exdest/$EXSNAP/data/cache" ] || fail "exclude did not exclude cache dir"
validate_bag "$T/exdest/$EXSNAP"
run_ok verify "$EXDEST" "$EXSNAP"
grep -q "snapshot $EXSNAP: OK" "$OUT" || fail "verify excluded snapshot: $(cat "$OUT")"
run_ok restore "$EXDEST" "$EXSNAP" "$T/out/exrestore"
[ "$(cat "$T/out/exrestore/keep.txt")" = "keep" ] || fail "exclude restore keep.txt wrong"
[ ! -e "$T/out/exrestore/drop.tmp" ] || fail "exclude restore included excluded file"

# --- Hardlinks within one backup ---
mkdir -p "$T/hlsrc"
printf 'shared\n' > "$T/hlsrc/orig.txt"
ln "$T/hlsrc/orig.txt" "$T/hlsrc/same1.txt"
ln "$T/hlsrc/orig.txt" "$T/hlsrc/same2.txt"
printf 'other\n' > "$T/hlsrc/other.txt"
HLDEST="user1@127.0.0.1:$T/hldest"
run_ok backup "$T/hlsrc" "$HLDEST"
run_ok list "$HLDEST"
HLSNAP=$(cat "$OUT")
I1=$(stat -c '%i' "$T/hldest/$HLSNAP/data/orig.txt")
I2=$(stat -c '%i' "$T/hldest/$HLSNAP/data/same1.txt")
I3=$(stat -c '%i' "$T/hldest/$HLSNAP/data/same2.txt")
[ "$I1" = "$I2" ] && [ "$I2" = "$I3" ] || fail "hardlinks within snapshot not preserved"
[ "$I1" != "$(stat -c '%i' "$T/hldest/$HLSNAP/data/other.txt")" ] || fail "distinct files wrongly linked"
[ "$(stat -c '%h' "$T/hldest/$HLSNAP/data/orig.txt")" -ge 3 ] || fail "hardlink count wrong"
validate_bag "$T/hldest/$HLSNAP"

# --- Sparse file preservation ---
mkdir -p "$T/sparsesrc"
python3 - "$T/sparsesrc/sparse.bin" <<'PY'
import sys
size = 4 * 1024 * 1024
with open(sys.argv[1], 'wb') as f:
    f.truncate(size)
    f.seek(size - 16)
    f.write(b'sparse tail data')
PY
SPARSEDEST="user1@127.0.0.1:$T/sparsedest"
run_ok backup "$T/sparsesrc" "$SPARSEDEST"
run_ok list "$SPARSEDEST"
SPSNAP=$(cat "$OUT")
SRC_SIZE=$(stat -c '%s' "$T/sparsesrc/sparse.bin")
DST_SIZE=$(stat -c '%s' "$T/sparsedest/$SPSNAP/data/sparse.bin")
DST_BLOCKS=$(stat -c '%b' "$T/sparsedest/$SPSNAP/data/sparse.bin")
[ "$DST_SIZE" = "$SRC_SIZE" ] || fail "sparse file size changed"
[ "$DST_BLOCKS" -lt "$((SRC_SIZE / 512 / 2))" ] || fail "sparse file not preserved: blocks=$DST_BLOCKS size=$DST_SIZE"
cmp "$T/sparsesrc/sparse.bin" "$T/sparsedest/$SPSNAP/data/sparse.bin" || fail "sparse file content differs"
validate_bag "$T/sparsedest/$SPSNAP"

# --- xattrs and ACLs when source/destination support them ---
mkdir -p "$T/xsrc"
printf 'meta\n' > "$T/xsrc/meta.txt"
XOK=0
if python3 - "$T/xsrc/meta.txt" <<'PY'
import os, sys
os.setxattr(sys.argv[1], 'user.lifesaver', b'hello')
PY
then
    XOK=1
fi
ACLOK=0
if command -v setfacl >/dev/null 2>&1; then
    if setfacl -m u:root:r-- "$T/xsrc/meta.txt" 2>/dev/null; then
        ACLOK=1
    fi
fi
XDEST="user1@127.0.0.1:$T/xdest"
run_ok backup "$T/xsrc" "$XDEST"
run_ok list "$XDEST"
XSNAP=$(cat "$OUT")
if [ "$XOK" = 1 ]; then
    if ! python3 - "$T/xdest/$XSNAP/data/meta.txt" <<'PY'
import os, sys
assert os.getxattr(sys.argv[1], 'user.lifesaver') == b'hello'
PY
    then
        fail "xattr not preserved"
    fi
fi
if [ "$ACLOK" = 1 ]; then
    getfacl -p "$T/xdest/$XSNAP/data/meta.txt" | grep -q '^user:root:r--' || fail "ACL not preserved"
fi
validate_bag "$T/xdest/$XSNAP"

# --- Bandwidth limit option ---
BWDEST="user1@127.0.0.1:$T/bwdest"
run_ok backup --dry-run --bwlimit 50 "$T/hlsrc" "$BWDEST"
grep -q '^bwlimit  50 KB/s$' "$OUT" || fail "dry-run bwlimit line: $(cat "$OUT")"
grep -q '^transfer  other.txt$' "$OUT" || fail "dry-run bwlimit transfer missing: $(cat "$OUT")"
[ ! -e "$T/bwdest" ] || fail "bwlimit dry-run created destination"
run_ok backup --bwlimit=50000 "$T/hlsrc" "$BWDEST"
run_ok list "$BWDEST"
BWSNAP=$(cat "$OUT")
validate_bag "$T/bwdest/$BWSNAP"
run_ok verify "$BWDEST" "$BWSNAP"
grep -q "snapshot $BWSNAP: OK" "$OUT" || fail "bwlimit verify failed: $(cat "$OUT")"

# --- Archive bag (single tar.zst in data/) ---
mkdir -p "$T/arcsrc/sub/deep"
printf 'archive a\n' > "$T/arcsrc/a.txt"
printf 'archive b\n' > "$T/arcsrc/sub/b.txt"
printf 'deep\n' > "$T/arcsrc/sub/deep/c.txt"
ln -s a.txt "$T/arcsrc/link.txt"
ARCDEST="user1@127.0.0.1:$T/arcdest"
run_ok backup --dry-run --archive "$T/arcsrc" "$ARCDEST"
grep -q '^transfer  archive.tar.zst$' "$OUT" || fail "archive dry-run output: $(cat "$OUT")"
[ ! -e "$T/arcdest" ] || fail "archive dry-run created destination"

run_ok backup --archive "$T/arcsrc" "$ARCDEST"
run_ok list "$ARCDEST"
ARCSNAP=$(cat "$OUT")
[ "$(find "$T/arcdest/$ARCSNAP/data" -mindepth 1 -maxdepth 1 | wc -l | tr -d ' ')" = "1" ] || fail "archive data not single file"
[ -f "$T/arcdest/$ARCSNAP/data/archive.tar.zst" ] || fail "archive.tar.zst missing"
grep -q '^Lifesaver-Format: archive$' "$T/arcdest/$ARCSNAP/bag-info.txt" || fail "archive format marker missing"
validate_bag "$T/arcdest/$ARCSNAP"
run_ok verify "$ARCDEST" "$ARCSNAP"
grep -q "snapshot $ARCSNAP: OK" "$OUT" || fail "archive verify failed: $(cat "$OUT")"

run_ok list "$ARCDEST" "$ARCSNAP"
EXPECT_ARC=$(printf '%s\n%s\n%s\n%s' 'a.txt' 'link.txt' 'sub/b.txt' 'sub/deep/c.txt')
[ "$(cat "$OUT")" = "$EXPECT_ARC" ] || fail "archive member listing: $(cat "$OUT")"

run_ok restore "$ARCDEST" "$ARCSNAP" "$T/out/arcwhole"
[ "$(cat "$T/out/arcwhole/a.txt")" = "archive a" ] || fail "archive whole restore a.txt"
[ "$(cat "$T/out/arcwhole/sub/deep/c.txt")" = "deep" ] || fail "archive whole restore nested file"
[ -L "$T/out/arcwhole/link.txt" ] || fail "archive whole restore symlink missing"
[ "$(readlink "$T/out/arcwhole/link.txt")" = "a.txt" ] || fail "archive whole restore symlink target"

run_ok restore "$ARCDEST" "$ARCSNAP" "sub/b.txt" "$T/out/arcmember"
[ "$(cat "$T/out/arcmember/sub/b.txt")" = "archive b" ] || fail "archive member restore content"
[ ! -e "$T/out/arcmember/a.txt" ] || fail "archive member restore copied sibling"

run_ok restore "$ARCDEST" "$ARCSNAP" "sub" "$T/out/arcdir"
[ "$(cat "$T/out/arcdir/sub/b.txt")" = "archive b" ] || fail "archive subdir restore b.txt"
[ "$(cat "$T/out/arcdir/sub/deep/c.txt")" = "deep" ] || fail "archive subdir restore nested"
[ ! -e "$T/out/arcdir/a.txt" ] || fail "archive subdir restore copied sibling"

run_fail restore "$ARCDEST" "$ARCSNAP" "nope.txt" "$T/out/arcmissing"

# --- Optional archive encryption (gpg public-key and symmetric) ---
command -v gpg >/dev/null 2>&1 || fail "gpg not found for encryption tests"
mkdir -p "$T/gnupg"
chmod 700 "$T/gnupg"
GNUPGHOME="$T/gnupg" gpg --batch --pinentry-mode loopback --passphrase '' \
    --quick-generate-key 'lifesaver test <test@example.com>' default default never \
    >/dev/null 2>&1
KEYID=$(GNUPGHOME="$T/gnupg" gpg --batch --with-colons --list-keys | \
    awk -F: '/^fpr:/{print $10; exit}')
[ -n "$KEYID" ] || fail "gpg key generation failed"
mkdir -p "$T/encsrc/sub"
printf 'secret a\n' > "$T/encsrc/a.txt"
printf 'secret b\n' > "$T/encsrc/sub/b.txt"
ln -s a.txt "$T/encsrc/link.txt"
ENCDEST="user1@127.0.0.1:$T/encdest"
export GNUPGHOME="$T/gnupg"
run_ok backup --archive --encrypt-key "$KEYID" "$T/encsrc" "$ENCDEST"
run_ok list "$ENCDEST"
ENCSNAP=$(cat "$OUT")
ENCDIR="$T/encdest/$ENCSNAP"
[ -f "$ENCDIR/data/archive.tar.zst.gpg" ] || fail "encrypted archive file missing"
[ ! -e "$ENCDIR/data/archive.tar.zst" ] || fail "plaintext archive uploaded"
grep -q '^Lifesaver-Encryption: gpg$' "$ENCDIR/bag-info.txt" || fail "encryption marker missing"
grep -q '^Lifesaver-Encryption-Mode: public$' "$ENCDIR/bag-info.txt" || fail "public mode marker missing"
validate_bag "$ENCDIR"
run_ok verify "$ENCDEST" "$ENCSNAP"
grep -q "snapshot $ENCSNAP: OK" "$OUT" || fail "encrypted archive verify failed: $(cat "$OUT")"
gpg --batch --yes --no-tty --quiet --output "$T/dec.tar.zst" \
    --decrypt "$ENCDIR/data/archive.tar.zst.gpg" >/dev/null 2>&1
tar --zstd -tf "$T/dec.tar.zst" | grep -q 'a.txt' || fail "gpg decrypt/tar check failed"

run_ok list "$ENCDEST" "$ENCSNAP"
EXPECT_ENC=$(printf '%s\n%s\n%s' 'a.txt' 'link.txt' 'sub/b.txt')
[ "$(cat "$OUT")" = "$EXPECT_ENC" ] || fail "encrypted archive listing: $(cat "$OUT")"
run_ok restore "$ENCDEST" "$ENCSNAP" "$T/out/encwhole"
[ "$(cat "$T/out/encwhole/a.txt")" = "secret a" ] || fail "encrypted whole restore a.txt"
[ "$(cat "$T/out/encwhole/sub/b.txt")" = "secret b" ] || fail "encrypted whole restore sub/b.txt"
[ -L "$T/out/encwhole/link.txt" ] || fail "encrypted whole restore symlink"
run_ok restore "$ENCDEST" "$ENCSNAP" "sub/b.txt" "$T/out/encmember"
[ "$(cat "$T/out/encmember/sub/b.txt")" = "secret b" ] || fail "encrypted member restore"
[ ! -e "$T/out/encmember/a.txt" ] || fail "encrypted member restore copied sibling"

cp -a "$ENCDIR" "$T/encdest/2999-01-01_000000"
printf 'X' >> "$T/encdest/2999-01-01_000000/data/archive.tar.zst.gpg"
run_fail verify "$ENCDEST" "2999-01-01_000000"
grep -qi 'checksum mismatch' "$ERR" || fail "tampered encrypted verify: $(cat "$ERR")"

SYMDEST="user1@127.0.0.1:$T/symdest"
export PASSPHRASE="lifesaver-pass"
run_ok backup --archive --encrypt "$T/encsrc" "$SYMDEST"
run_ok list "$SYMDEST"
SYMSNAP=$(cat "$OUT")
grep -q '^Lifesaver-Encryption-Mode: symmetric$' "$T/symdest/$SYMSNAP/bag-info.txt" || fail "symmetric mode marker missing"
run_ok verify "$SYMDEST" "$SYMSNAP"
grep -q "snapshot $SYMSNAP: OK" "$OUT" || fail "symmetric verify failed: $(cat "$OUT")"
run_ok list "$SYMDEST" "$SYMSNAP"
[ "$(cat "$OUT")" = "$EXPECT_ENC" ] || fail "symmetric archive listing: $(cat "$OUT")"
export PASSPHRASE="wrong-secret"
run_fail restore "$SYMDEST" "$SYMSNAP" "$T/out/symbad"
export PASSPHRASE="lifesaver-pass"
run_ok restore "$SYMDEST" "$SYMSNAP" "a.txt" "$T/out/symsingle"
[ "$(cat "$T/out/symsingle/a.txt")" = "secret a" ] || fail "symmetric member restore"
unset PASSPHRASE
unset GNUPGHOME

# --- Named jobs config file and configtest ---
TAB=$(printf '\t')
CFG="$T/lifesaver.conf"
KEYID=${KEYID:-TESTKEY}
{
    printf 'config_version%s1\n' "$TAB"
    printf 'exclude%s*.bak\n' "$TAB"
    printf 'job%sphotos%s%s%suser1@127.0.0.1:%s%sexclude=*.tmp%sexclude_from=%s%sarchive%skeep=7%sstrategy=1:1 30:7 365:30%sbwlimit=500\n' \
        "$TAB" "$TAB" "$T/encsrc" "$TAB" "$T/cfgdest" "$TAB" "$TAB" "$T/excludes.txt" "$TAB" "$TAB" "$TAB" "$TAB"
    printf 'job%sdocs%s%s%suser1@127.0.0.1:%s%sencrypt_key=%s%sarchive%skeep=3\n' \
        "$TAB" "$TAB" "$T/exsrc" "$TAB" "$T/cfgdest2" "$TAB" "$KEYID" "$TAB" "$TAB"
    printf 'job%sblock\n' "$TAB"
    printf 'source%s%s\n' "$TAB" "$T/src"
    printf 'destination%suser1@127.0.0.1:%s\n' "$TAB" "$T/cfgdest3"
    printf 'archive\n'
    printf 'exclude%s*.log\n' "$TAB"
    printf 'keep%s5\n' "$TAB"
} > "$CFG"

run_ok -c "$CFG" configtest
[ "$(cat "$OUT")" = "Syntax OK" ] || fail "configtest output: $(cat "$OUT")"
run_ok configtest "$CFG"
[ "$(cat "$OUT")" = "Syntax OK" ] || fail "configtest positional output: $(cat "$OUT")"
run_ok -c "$CFG" jobs
[ "$(wc -l < "$OUT" | tr -d ' ')" = "3" ] || fail "jobs count: $(cat "$OUT")"
grep -q 'photos' "$OUT" || fail "jobs missing photos"
grep -q "$T/encsrc" "$OUT" || fail "jobs missing photos source"
grep -q 'exclude=\*.tmp' "$OUT" || fail "jobs missing exclude"
grep -q 'exclude=\*.bak' "$OUT" || fail "jobs missing global exclude"
grep -q 'keep=7' "$OUT" || fail "jobs missing keep"
grep -q 'strategy=1:1 30:7 365:30' "$OUT" || fail "jobs missing strategy"
grep -q 'bwlimit=500' "$OUT" || fail "jobs missing bwlimit"
grep -q "$T/cfgdest3" "$OUT" || fail "jobs missing block job destination"
grep -q 'exclude=\*.log' "$OUT" || fail "jobs missing block exclude"

printf 'config_version 1\njob%sp%s/tmp%suser1@127.0.0.1:/tmp/x\n' "$TAB" "$TAB" "$TAB" > "$T/bad_space.conf"
run_fail configtest "$T/bad_space.conf"
grep -qi 'missing tabs' "$ERR" || fail "configtest space error: $(cat "$ERR")"

printf 'job%sp%s/tmp%suser1@127.0.0.1:/tmp/x\n' "$TAB" "$TAB" "$TAB" > "$T/bad_noversion.conf"
run_fail configtest "$T/bad_noversion.conf"
grep -qi 'config_version was not defined' "$ERR" || fail "configtest noversion: $(cat "$ERR")"

printf 'config_version%s1\njob%sp%s/tmp%suser1@127.0.0.1:/tmp/x\njob%sp%s/tmp%suser1@127.0.0.1:/tmp/y\n' \
    "$TAB" "$TAB" "$TAB" "$TAB" "$TAB" "$TAB" "$TAB" "$TAB" > "$T/bad_dup.conf"
run_fail configtest "$T/bad_dup.conf"
grep -qi 'duplicate job name' "$ERR" || fail "configtest duplicate: $(cat "$ERR")"

printf 'config_version%s1\njob%sp%sdestination=user1@127.0.0.1:/tmp/x\n' "$TAB" "$TAB" "$TAB" > "$T/bad_nosource.conf"
run_fail configtest "$T/bad_nosource.conf"
grep -qi 'no source path' "$ERR" || fail "configtest nosource: $(cat "$ERR")"

printf 'config_version%s1\njob%sp%s/tmp%snohost\n' "$TAB" "$TAB" "$TAB" "$TAB" > "$T/bad_dest.conf"
run_fail configtest "$T/bad_dest.conf"
grep -qi 'invalid destination' "$ERR" || fail "configtest baddest: $(cat "$ERR")"

printf 'config_version%s1\njob%sp%s/tmp%suser1@127.0.0.1:/tmp/x%sencrypt\n' "$TAB" "$TAB" "$TAB" "$TAB" "$TAB" > "$T/bad_encrypt.conf"
run_fail configtest "$T/bad_encrypt.conf"
grep -qi 'encryption requires archive' "$ERR" || fail "configtest encrypt: $(cat "$ERR")"

printf 'config_version%s1\njob%sp%s/tmp%suser1@127.0.0.1:/tmp/x%sexclude=*.tmp%skeep=0\n' "$TAB" "$TAB" "$TAB" "$TAB" "$TAB" "$TAB" > "$T/bad_keep.conf"
run_fail configtest "$T/bad_keep.conf"
grep -qi 'keep must be at least 1' "$ERR" || fail "configtest keep: $(cat "$ERR")"

printf 'config_version%s1\njob%sp%s/tmp%suser1@127.0.0.1:/tmp/x%sstrategy=1:1 bad\n' "$TAB" "$TAB" "$TAB" "$TAB" "$TAB" > "$T/bad_strategy.conf"
run_fail configtest "$T/bad_strategy.conf"
grep -qi 'invalid retention strategy' "$ERR" || fail "configtest strategy: $(cat "$ERR")"

printf 'config_version%s1\nfrobnicate%s1\njob%sp%s/tmp%suser1@127.0.0.1:/tmp/x\n' "$TAB" "$TAB" "$TAB" "$TAB" "$TAB" > "$T/bad_unknown.conf"
run_fail configtest "$T/bad_unknown.conf"
grep -qi 'unknown directive' "$ERR" || fail "configtest unknown: $(cat "$ERR")"

run_fail -c "$T/does-not-exist.conf" configtest
grep -qi 'does not exist' "$ERR" || fail "configtest missing file: $(cat "$ERR")"

run_fail -c "$T/bad_noversion.conf" jobs

# --- Commands accept configured job names ---
printf 'drop tmp\n' > "$T/encsrc/drop.tmp"
printf 'drop bak\n' > "$T/encsrc/drop.bak"
run_ok -c "$CFG" backup --dry-run photos
grep -q '^bwlimit  500 KB/s$' "$OUT" || fail "job backup dry-run bwlimit: $(cat "$OUT")"
grep -q '^transfer  archive.tar.zst$' "$OUT" || fail "job backup dry-run archive: $(cat "$OUT")"
[ ! -e "$T/cfgdest" ] || fail "job dry-run created destination"

run_ok -c "$CFG" backup photos
run_ok -c "$CFG" list photos
J1=$(cat "$OUT")
[ -d "$T/cfgdest/$J1/data" ] || fail "job backup snapshot missing"
run_ok -c "$CFG" list photos "$J1"
grep -qx 'a.txt' "$OUT" || fail "job list missing a.txt: $(cat "$OUT")"
if grep -qE 'drop\.tmp|drop\.bak|secret\.key' "$OUT"; then
    fail "job excludes not applied: $(cat "$OUT")"
fi
run_ok -c "$CFG" verify photos "$J1"
grep -q "snapshot $J1: OK" "$OUT" || fail "job verify failed: $(cat "$OUT")"
run_ok -c "$CFG" restore photos "$J1" "$T/out/jobrestore"
[ "$(cat "$T/out/jobrestore/a.txt")" = "secret a" ] || fail "job restore a.txt"
[ ! -e "$T/out/jobrestore/drop.tmp" ] || fail "job restore included excluded tmp"
[ ! -e "$T/out/jobrestore/drop.bak" ] || fail "job restore included global excluded bak"

sleep 1
printf 'secret a2\n' > "$T/encsrc/a.txt"
run_ok -c "$CFG" backup photos
run_ok -c "$CFG" list photos
J2=$(sed -n '1p' "$OUT")
J1OLD=$(sed -n '2p' "$OUT")
run_ok -c "$CFG" diff photos "$J1OLD" "$J2"
grep -q '^changed  archive.tar.zst$' "$OUT" || fail "job diff snapshots: $(cat "$OUT")"
run_ok -c "$CFG" diff photos "$J2"
run_ok -c "$CFG" prune photos --dry-run
[ -z "$(cat "$OUT")" ] || fail "job prune dry-run unexpected: $(cat "$OUT")"
run_ok -c "$CFG" prune photos --keep 1
grep -q "deleted $J1OLD" "$OUT" || fail "job prune output: $(cat "$OUT")"
[ ! -e "$T/cfgdest/$J1OLD" ] || fail "job prune kept old snapshot"

export GNUPGHOME="$T/gnupg"
run_ok -c "$CFG" backup docs
run_ok -c "$CFG" list docs
D1=$(cat "$OUT")
[ -f "$T/cfgdest2/$D1/data/archive.tar.zst.gpg" ] || fail "job encrypt archive payload missing"
run_ok -c "$CFG" verify docs "$D1"
grep -q "snapshot $D1: OK" "$OUT" || fail "job docs verify failed: $(cat "$OUT")"
run_ok -c "$CFG" restore docs "$D1" "$T/out/jobdocs"
[ "$(cat "$T/out/jobdocs/keep.txt")" = "keep" ] || fail "job docs restore keep.txt"
[ "$(cat "$T/out/jobdocs/secret.key")" = "secret" ] || fail "job docs restore secret.key"
unset GNUPGHOME

# --- Export snapshot or member as tar ---
mkdir -p "$T/out" "$T/expsrc/sub" "$T/expsrc/empty"
printf 'alpha\n' > "$T/expsrc/a.txt"
printf 'beta\n' > "$T/expsrc/sub/b.txt"
EXPDEST="user1@127.0.0.1:$T/expdest"
run_ok backup "$T/expsrc" "$EXPDEST"
run_ok list "$EXPDEST"
EXPSNAP=$(cat "$OUT")
run_ok export-tar "$EXPDEST" "$EXPSNAP" "$T/out/export.tar"
tar -tf "$T/out/export.tar" | grep -qx 'a.txt' || fail "export tar missing a.txt"
tar -tf "$T/out/export.tar" | grep -qx 'sub/b.txt' || fail "export tar missing sub/b.txt"
mkdir -p "$T/out/exp_plain"
tar -xf "$T/out/export.tar" -C "$T/out/exp_plain"
diff -r "$T/expsrc" "$T/out/exp_plain" >/dev/null || fail "export whole tar differs from source"

run_ok export-tar "$EXPDEST" "$EXPSNAP" "$T/out/member.tar" "sub/b.txt"
tar -tf "$T/out/member.tar" | grep -qx 'sub/b.txt' || fail "member export missing sub/b.txt"
if tar -tf "$T/out/member.tar" | grep -qx 'a.txt'; then
    fail "member export included sibling a.txt"
fi
mkdir -p "$T/out/exp_member"
tar -xf "$T/out/member.tar" -C "$T/out/exp_member"
[ "$(cat "$T/out/exp_member/sub/b.txt")" = "beta" ] || fail "member export content wrong"

run_ok export-tar "$EXPDEST" "$EXPSNAP" "-"
tar -tf "$OUT" | grep -qx 'a.txt' || fail "stdout export tar missing a.txt"

run_ok export-tar "$EXPDEST" "$EXPSNAP" "$T/out/export.tar.zst"
tar --zstd -tf "$T/out/export.tar.zst" | grep -qx 'a.txt' || fail "zst export auto-compress failed"

run_ok export-tar "$ARCDEST" "$ARCSNAP" "$T/out/arc-export.tar"
tar -tf "$T/out/arc-export.tar" | grep -q 'sub/b.txt' || fail "archive export missing sub/b.txt"
mkdir -p "$T/out/exp_arc"
tar -xf "$T/out/arc-export.tar" -C "$T/out/exp_arc"
[ "$(cat "$T/out/exp_arc/a.txt")" = "archive a" ] || fail "archive export content"
[ -L "$T/out/exp_arc/link.txt" ] || fail "archive export symlink"

export GNUPGHOME="$T/gnupg"
run_ok export-tar "$ENCDEST" "$ENCSNAP" "$T/out/enc-export.tar" "sub/b.txt"
mkdir -p "$T/out/exp_enc"
tar -xf "$T/out/enc-export.tar" -C "$T/out/exp_enc"
[ "$(cat "$T/out/exp_enc/sub/b.txt")" = "secret b" ] || fail "encrypted archive member export"
unset GNUPGHOME

run_ok -c "$CFG" export-tar photos "$J2" "$T/out/job-export.tar"
mkdir -p "$T/out/exp_job"
tar -xf "$T/out/job-export.tar" -C "$T/out/exp_job"
[ "$(cat "$T/out/exp_job/a.txt")" = "secret a2" ] || fail "job export content"

run_fail export-tar "$EXPDEST" "$EXPSNAP" "$T/out/bad-export.tar" "nope.txt"
[ ! -e "$T/out/bad-export.tar" ] || fail "failed export left output file"

# --- Delete and rename a named snapshot ---
mkdir -p "$T/opssrc/sub"
printf 'one\n' > "$T/opssrc/keep.txt"
printf 'two\n' > "$T/opssrc/sub/file.txt"
OPSDEST="user1@127.0.0.1:$T/opsdest"
run_ok backup "$T/opssrc" "$OPSDEST"
sleep 1
printf 'changed\n' > "$T/opssrc/keep.txt"
run_ok backup "$T/opssrc" "$OPSDEST"
sleep 1
printf 'new\n' > "$T/opssrc/new.txt"
run_ok backup "$T/opssrc" "$OPSDEST"
run_ok list "$OPSDEST"
O3=$(sed -n '1p' "$OUT")
O2=$(sed -n '2p' "$OUT")
O1=$(sed -n '3p' "$OUT")
INO_BEFORE=$(stat -c '%i' "$T/opsdest/$O2/data/sub/file.txt")

run_ok delete "$OPSDEST" "$O1" --dry-run
grep -q "would delete $O1" "$OUT" || fail "delete dry-run output: $(cat "$OUT")"
[ -d "$T/opsdest/$O1" ] || fail "delete dry-run removed snapshot"

run_fail delete "$OPSDEST" "$O3"
grep -qi 'refusing to delete newest' "$ERR" || fail "delete newest guard: $(cat "$ERR")"
[ -d "$T/opsdest/$O3" ] || fail "refused delete removed newest"

run_ok delete "$OPSDEST" "$O1"
grep -q "deleted $O1" "$OUT" || fail "delete output: $(cat "$OUT")"
[ ! -e "$T/opsdest/$O1" ] || fail "delete kept snapshot"
[ -f "$T/opsdest/$O2/data/sub/file.txt" ] || fail "delete damaged sibling snapshot"
[ "$(stat -c '%i' "$T/opsdest/$O2/data/sub/file.txt")" = "$INO_BEFORE" ] || fail "delete changed sibling inode"
validate_bag "$T/opsdest/$O2"
run_ok verify "$OPSDEST" "$O2"
grep -q "snapshot $O2: OK" "$OUT" || fail "verify after delete: $(cat "$OUT")"

run_ok delete "$OPSDEST" "$O3" --force
[ ! -e "$T/opsdest/$O3" ] || fail "force delete kept newest"
run_ok list "$OPSDEST"
[ "$(cat "$OUT")" = "$O2" ] || fail "list after delete: $(cat "$OUT")"

run_ok rename "$OPSDEST" "$O2" "kept-snapshot"
grep -q "renamed $O2 -> kept-snapshot" "$OUT" || fail "rename output: $(cat "$OUT")"
[ ! -e "$T/opsdest/$O2" ] || fail "rename kept old name"
[ -d "$T/opsdest/kept-snapshot" ] || fail "rename missing new name"
validate_bag "$T/opsdest/kept-snapshot"
run_ok list "$OPSDEST"
[ "$(cat "$OUT")" = "kept-snapshot" ] || fail "renamed snapshot not listed: $(cat "$OUT")"
run_ok verify "$OPSDEST" "kept-snapshot"
grep -q "snapshot kept-snapshot: OK" "$OUT" || fail "verify renamed snapshot: $(cat "$OUT")"
run_ok restore "$OPSDEST" "kept-snapshot" "$T/out/opsrestore"
[ "$(cat "$T/out/opsrestore/keep.txt")" = "changed" ] || fail "restore renamed snapshot"

run_fail rename "$OPSDEST" "kept-snapshot" "../bad"
[ -d "$T/opsdest/kept-snapshot" ] || fail "unsafe rename changed snapshot"
run_fail rename "$OPSDEST" "missing" "newname"
run_fail delete "$OPSDEST" "missing"
run_fail delete "$OPSDEST" "kept-snapshot"
[ -d "$T/opsdest/kept-snapshot" ] || fail "delete without force removed sole newest"

run_ok -c "$CFG" rename photos "$J2" "job-renamed"
run_ok -c "$CFG" list photos
[ "$(cat "$OUT")" = "job-renamed" ] || fail "job rename list: $(cat "$OUT")"
run_ok -c "$CFG" delete photos "job-renamed" --force
[ ! -e "$T/cfgdest/job-renamed" ] || fail "job delete kept snapshot"

# --- Resume interrupted large transfer (rsync --partial-dir) ---
mkdir -p "$T/resumesrc"
python3 - "$T/resumesrc/big.bin" <<'PY'
import os, sys
size = 2 * 1024 * 1024
with open(sys.argv[1], 'wb') as f:
    f.write(os.urandom(size))
PY
RESUMEDEST="user1@127.0.0.1:$T/resumedest"
LIFESAVER_SSH_PORT="$PORT" HOME="$T/home" \
    SSH_AUTH_SOCK="${SSH_AUTH_SOCK:-}" \
    setsid "$BIN" backup --bwlimit 200 "$T/resumesrc" "$RESUMEDEST" \
    >"$T/resume1.out" 2>"$T/resume1.err" &
RESUME_BG=$!
seen=0
PART=""
i=0
while [ "$i" -lt 600 ]; do
    PART=$(find "$T/resumedest" -type f -path '*/.tmp-*/data/.big.bin.*' 2>/dev/null | head -n 1)
    if [ -n "$PART" ]; then
        PS=$(stat -c '%s' "$PART" 2>/dev/null || echo 0)
        if [ "$PS" -ge 200000 ]; then seen=1; break; fi
    fi
    kill -0 "$RESUME_BG" 2>/dev/null || break
    sleep 0.05
    i=$((i + 1))
done
if [ "$seen" != "1" ]; then
    kill -9 "-$RESUME_BG" 2>/dev/null || true
    wait "$RESUME_BG" 2>/dev/null || true
    fail "did not observe partial file during throttled backup: $(cat "$T/resume1.err" 2>/dev/null)"
fi
kill -9 "-$RESUME_BG" 2>/dev/null || true
wait "$RESUME_BG" 2>/dev/null || true
sleep 0.3
[ -f "$T/resumedest/.lifesaver.lock" ] || fail "expected stale lock after partial kill"
run_ok backup "$T/resumesrc" "$RESUMEDEST"
grep -qi 'resuming incomplete backup' "$ERR" || fail "partial resume notice missing: $(cat "$ERR")"
TRANSFERRED=$(sed -n 's/.*(1 files, 1 transferred, 0 hardlinked, \([0-9][0-9]*\) bytes).*/\1/p' "$ERR")
[ -n "$TRANSFERRED" ] || fail "could not parse resume stats: $(cat "$ERR")"
SIZE=$(stat -c '%s' "$T/resumesrc/big.bin")
[ "$TRANSFERRED" -lt "$SIZE" ] || fail "resume retransferred full file: $TRANSFERRED >= $SIZE"
run_ok list "$RESUMEDEST"
RSNAP=$(cat "$OUT")
cmp "$T/resumesrc/big.bin" "$T/resumedest/$RSNAP/data/big.bin" || fail "resumed file content differs"
validate_bag "$T/resumedest/$RSNAP"
[ -z "$(ls -a "$T/resumedest" | grep '^\.tmp-' || true)" ] || fail "temp left after partial resume"
[ -z "$(find "$T/resumedest/$RSNAP/data" -name '.rsync-partial' -print)" ] || fail "rsync partial dir left in snapshot"

# --- Logging and run summary ---
mkdir -p "$T/logsrc/sub"
printf 'log one\n' > "$T/logsrc/file.txt"
printf 'log two\n' > "$T/logsrc/sub/file2.txt"
LOGDEST="user1@127.0.0.1:$T/logdest"
LOGDIR="$T/logs"
run_ok backup --log-dir "$LOGDIR" "$T/logsrc" "$LOGDEST"
LOGFILE=$(find "$LOGDIR" -name '*.log' | head -n 1)
[ -n "$LOGFILE" ] && [ -f "$LOGFILE" ] || fail "log dir file missing"
grep -Eq '^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z backup start ' "$LOGFILE" || fail "log start line: $(cat "$LOGFILE")"
grep -q 'source=' "$LOGFILE" || fail "log missing source"
grep -q 'destination=' "$LOGFILE" || fail "log missing destination"
grep -q 'status=ok' "$LOGFILE" || fail "log missing ok status"
grep -q 'outcome=success' "$LOGFILE" || fail "log missing success outcome"
grep -q 'files=2' "$LOGFILE" || fail "log missing summary counts"
grep -Eq '^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z backup finish ' "$LOGFILE" || fail "log finish line missing"

mkdir -p "$T/logfailsrc"
printf 'ok\n' > "$T/logfailsrc/f.txt"
ln -s missing-target "$T/logfailsrc/dangling"
LOGDIR2="$T/logs2"
run_fail backup --log-dir "$LOGDIR2" "$T/logfailsrc" "user1@127.0.0.1:$T/logfaildest"
LOGFILE2=$(find "$LOGDIR2" -name '*.log' | head -n 1)
[ -n "$LOGFILE2" ] && [ -f "$LOGFILE2" ] || fail "failure log file missing"
grep -q 'status=error' "$LOGFILE2" || fail "failure log status: $(cat "$LOGFILE2")"
grep -q 'outcome=failure' "$LOGFILE2" || fail "failure log outcome"
grep -q 'error=' "$LOGFILE2" || fail "failure log error missing"

LOGDEST2="user1@127.0.0.1:$T/logdest2"
run_ok backup --log-to-destination "$T/logsrc" "$LOGDEST2"
RLOG=$(find "$T/logdest2/.lifesaver" -name '*.log' | head -n 1)
[ -n "$RLOG" ] && [ -f "$RLOG" ] || fail "remote log missing in destination"
grep -q 'status=ok' "$RLOG" || fail "remote log status"
grep -q 'outcome=success' "$RLOG" || fail "remote log outcome"
grep -q 'source=' "$RLOG" || fail "remote log source"
run_ok list "$LOGDEST2"
[ "$(wc -l < "$OUT" | tr -d ' ')" = "1" ] || fail "remote log affected snapshot list"

[ -f "$T/home/.lifesaver/photos.log" ] || fail "per-job default log missing"
grep -q 'job=photos' "$T/home/.lifesaver/photos.log" || fail "per-job default log job"
grep -q 'outcome=success' "$T/home/.lifesaver/photos.log" || fail "per-job default log outcome"

echo "test: OK"
