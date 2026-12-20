# Scheduling lifesaver

Run lifesaver from cron or a systemd timer using a named job in
`/etc/lifesaver.conf` (or `-c FILE`). One backup per destination at a time is
enforced by the lock file on the destination; a second run against the same
destination exits non-zero cleanly.

## Logging

- `--log-dir DIR`: write a timestamped log file per run in `DIR`
  (`<job>-<timestamp>.log` or `<timestamp>.log`), kept for scheduled runs.
- `--log-to-destination`: write the log on the destination in
  `<destination>/.lifesaver/<job>-<timestamp>.log` (via SFTP).
- A named job run with neither option appends to
  `$HOME/.lifesaver/<job>.log`.

Each log has UTC ISO timestamped `backup start ...` and `backup finish ...`
lines with source, destination, job, outcome, snapshot name and transfer
counts (or the error on failure).

## Cron

Run the backup for a configured job and keep logs in `/var/log/lifesaver`:

```cron
# m   h  dom mon dow   command
15    2   *   *   *    /usr/local/bin/lifesaver -c /etc/lifesaver.conf --log-dir /var/log/lifesaver backup photos
30    2   *   *   0    /usr/local/bin/lifesaver -c /etc/lifesaver.conf --log-dir /var/log/lifesaver prune photos
```

Run a backup and send the run log to the destination instead:

```cron
15    2   *   *   *    /usr/local/bin/lifesaver -c /etc/lifesaver.conf --log-to-destination backup photos
```

Notes for cron:

- The cron environment must provide `SSH_AUTH_SOCK` (for agent auth) and
  `HOME` with a matching `~/.ssh/known_hosts`. For GPG archive jobs also set
  `GNUPGHOME` (and `PASSPHRASE` for symmetric encryption).
- The destination lock prevents overlapping runs; if a previous run is still
  active, the new run exits `1` and logs the failure.
- Exit code `0` means success; any non-zero value means the run failed and can
  be used by cron mail/monitoring. `2` is a command-line/configuration usage
  error.

## systemd timer

Install a oneshot service and a timer. Adjust paths, the config file and the
job name.

`/etc/systemd/system/lifesaver-photos.service`:

```ini
[Unit]
Description=lifesaver backup photos
After=network-online.target
Wants=network-online.target

[Service]
Type=oneshot
Environment=HOME=/root
Environment=GNUPGHOME=/root/.gnupg
Environment=SSH_AUTH_SOCK=/run/keyholder/ssh_auth_sock
ExecStart=/usr/local/bin/lifesaver -c /etc/lifesaver.conf --log-dir /var/log/lifesaver backup photos
```

`/etc/systemd/system/lifesaver-photos.timer`:

```ini
[Unit]
Description=Daily lifesaver photos backup

[Timer]
OnCalendar=*-*-* 02:15:00
Persistent=true
RandomizedDelaySec=5m
Unit=lifesaver-photos.service

[Install]
WantedBy=timers.target
```

Enable it:

```sh
sudo systemctl daemon-reload
sudo systemctl enable --now lifesaver-photos.timer
systemctl list-timers lifesaver-photos.timer
journalctl -u lifesaver-photos.service
```

For a per-user timer, `systemctl --user` works too; ensure `SSH_AUTH_SOCK`
from the user's agent is available to the service (for example with
`systemctl --user import-environment SSH_AUTH_SOCK` or
`Environment=SSH_AUTH_SOCK=%t/ssh-agent.socket`).

A failing backup/verify command exits `1`, so systemd marks the unit failed
and `systemctl status` / `journalctl` show the error; the run log in
`/var/log/lifesaver` (or on the destination with `--log-to-destination`)
contains the timestamped start/finish and error line.
