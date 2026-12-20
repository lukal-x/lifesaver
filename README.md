# lifesaver

Point lifesaver at a local directory and a remote `user@host:path`
destination; create dated BagIt snapshot bags on the destination.

Each snapshot is a BagIt bag (RFC 8493) with `bagit.txt`, `bag-info.txt`,
`data/`, `manifest-sha256.txt` and `tagmanifest-sha256.txt`. Plain-file bags
store the source tree as-is under `data/`; unchanged files are hardlinked from
the previous snapshot with `rsync --link-dest`. Archive bags store a single
`data/archive.tar.zst`, optionally encrypted client-side with GPG before
upload.

## Build and test

```sh
make             # build/build/lifesaver
make test        # functional end-to-end suite (needs local sshd/sftp-server)
make leakcheck   # ASan/LSan cycle test
```

Runtime dependencies: `rsync`, `ssh`, embedded Python 3 (from the build
environment), GNU `tar` + `zstd` for archive bags, and `gpg` when archive
encryption is used.

## Usage

```txt
lifesaver backup  [--dry-run] [--archive [--encrypt-key KEY]... | --encrypt]
                  [--exclude PAT]... [--exclude-from FILE] [--bwlimit KB/s]
                  <dir> <user@host:path>
lifesaver list    <user@host:path> [snapshot]
lifesaver export-tar <user@host:path> <snapshot> <file|-> [path...]
lifesaver diff    <user@host:path> <snap1> <snap2>
lifesaver diff    <dir> <user@host:path> <snapshot>
lifesaver restore <user@host:path> <snapshot> <dir>
lifesaver restore <user@host:path> <snapshot> <path> <dir>
lifesaver verify  <user@host:path> <snapshot>
lifesaver prune   <user@host:path> [--keep N | --strategy STR] [--dry-run]
lifesaver delete  <user@host:path> <snapshot> [--dry-run] [--force]
lifesaver rename  <user@host:path> <snapshot> <new-snapshot>
lifesaver [-c FILE] jobs
lifesaver [-c FILE] configtest
```

Most commands that take `<user@host:path>` also accept a configured job name
instead (`backup photos`, `list photos`, `verify photos <snap>`,
`restore photos <snap> <dir>`, `prune photos`, `diff photos <snap1> <snap2>`,
`delete photos <snap>`, `rename photos <old> <new>`, `export-tar photos ...`).

SSH authentication uses `ssh-agent`; host keys are verified against
`~/.ssh/known_hosts`.

### Optional flags

- `--dry-run` (`-n`) on `backup`: show transfer/hardlink/delete actions
  without writing to the destination.
- `--archive`: build an archive bag (`data/archive.tar.zst`) instead of a
  plain-file bag.
- `--encrypt-key KEY` (repeatable) or `--encrypt` (symmetric, using
  `PASSPHRASE`): GPG-encrypt archive bags client-side before upload
  (`data/archive.tar.zst.gpg`). Restore/export/verify decrypt as needed.
- `--exclude PATTERN` (repeatable), `--exclude-from FILE`: rsync/tar
  exclusions.
- `--bwlimit KB/s`: pass rsync `--bwlimit`.
- `--log-dir DIR` / `--log-to-destination`: write timestamped run logs (see
  [docs/scheduling.md](docs/scheduling.md)).

## Configuration

The default config file is `/etc/lifesaver.conf`; use `-c FILE` or
`--config FILE` (or `LIFESAVER_CONFIG`) to point elsewhere. The format follows
rsnapshot's tab-separated style: blank lines and `#` comments are ignored and
fields must be separated by tabs.

```conf
config_version	1
exclude	*.bak
job	photos	/srv/photos	backup@host:/backups/photos	archive	keep=7	strategy=1:1 30:7 365:30
job	docs	/home/me/docs	backup@host:/backups/docs	exclude=*.tmp	exclude_from=/home/me/exclude.txt	encrypt_key=KEYID	archive	keep=30
```

Jobs can also be written in block form:

```conf
job	docs
source	/home/me/docs
destination	backup@host:/backups/docs
archive
exclude	*.tmp
keep	30
```

Job options: `source`, `destination`, `exclude=`, `exclude_from=`,
`archive`, `encrypt`, `encrypt_key=`, `keep=`, `strategy=`, `bwlimit=`.
Global `exclude` / `exclude_from` lines apply to all jobs.
`lifesaver configtest` prints `Syntax OK` and exits 0 when valid, otherwise
prints `ERROR: file on line N: ...` to stderr and exits non-zero.

## Scheduling

See [docs/scheduling.md](docs/scheduling.md) for cron and systemd timer
examples using the job config, `--log-dir` or `--log-to-destination`, and
exit-code handling.

## Exit codes

- `0`: successful operation (backup created, list/export/restore/verify/diff
  succeeded, prune/delete/rename succeeded, valid configtest).
- `1`: operational or validation failure (backup/transfer/verify/restore
  failed, destination lock held, unknown job, invalid config, unknown
  snapshot, failed prune/delete/rename).
- `2`: command-line usage error or invalid destination specification.

Cron and systemd consider any non-zero exit a failure, which matches these
codes; run logs also record `status=ok outcome=success` or
`status=error outcome=failure`.
