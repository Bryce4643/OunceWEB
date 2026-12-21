# nx2dl, the background downloader

A kaiHEN plugin (`/kaihen/plugins/nx2dl.nso`) that downloads files with the
browser closed or a game running. The browser hands it every download (after
asking you first). An in-game overlay showing progress is coming with the
next Ultrahand release.

- HTTP and HTTPS (Horizon's own TLS), redirects, keep-alive.
- Files are fetched in 16 MiB chunks over up to 4 connections (`max_conns`).
  A server that answers 429 or 503 ("too many") gets one connection fewer.
- Stops and reboots resume where they left off: each job keeps a chunk map in
  `sdmc:/nx2dl/jobs/<id>.ini`, and the file is `<name>.part` until it is done.
- New files land in `sdmc:/switch/ounceweb/Downloads` (the browser's
  Downloads), `download_dir` in `sdmc:/nx2dl/config.ini`.

## Files on the SD card

| Path | What |
|---|---|
| `nx2dl/config.ini` | settings, written with defaults on first start |
| `nx2dl/inbox/*.job` | new downloads: `url=`, optional `name=`, `dir=`, `header=` lines |
| `nx2dl/jobs/<id>.ini` | each download's state |
| `nx2dl/log.txt` | what the plugin did, for bug reports |

## Testing the plugin on its own

1. Copy `kaihen/plugins/nx2dl.nso` from the build to the SD card and restart.
2. Copy `examples/test.job` into `sdmc:/nx2dl/inbox/` (any file manager,
   such as OunceShell, or FTP).
3. Within a couple of seconds the plugin picks it up and downloads 1 GB to
   `sdmc:/switch/ounceweb/Downloads/nx2dl-test-1GB.bin.part`. Close
   everything or start a game: it keeps going.
4. `nx2dl/jobs/1.ini` shows the chunk map filling up; `nx2dl/log.txt` shows
   each step. When it is done the `.part` is renamed.

To test resume, restart the console halfway: after the reboot it carries on
from the chunks it had.

## Protocol

`common/nx2dl_proto.h` (commands) and `common/nx2dl_client.h` (helpers for
the browser and the overlay). Plugin IPC is 64 bytes each way, so new jobs
go through the inbox folder, and the client then sends `ScanInbox`.
