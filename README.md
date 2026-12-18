# printx-printer-app

Use the **Evebot Print X** handheld printer like any other network printer. This is a
[PAPPL](https://www.msweet.org/pappl) *Printer Application*: it shows the Print X to your
devices as an IPP Everywhere / AirPrint / Mopria printer, so Windows, macOS, Linux, Android
and iOS print to it with their built-in drivers - from Word, a browser, the gallery app...

Part of [**printx-liberated**](https://github.com/theNorr/printx-liberated) - start there
for the overview, the protocol and the print format.

> Not affiliated with or endorsed by Evebot / Shenzhen Eve-Innovations.

PAPPL (by the author of CUPS) does the standard parts: IPP, discovery via DNS-SD, the job
queue and the web interface. This repository adds the Print X driver: it collects the
pages, trims and stacks them, encodes the swaths and streams them to the printer while you
sweep it over the paper. Printer Applications are what CUPS uses for printers without
driverless IPP from CUPS 3 on, so nothing here has to be merged into CUPS.

## How a job prints

* White margins are trimmed and the pages are stacked into one strip, so a Word page with
  two lines of text costs one or two sweeps instead of 24.
* Content keeps its real size when it fits the 180 mm sweep, otherwise it is scaled down.
* After you press *Print*, hold the Print X on the paper and sweep once per 12.5 mm strip.
  The job status shows which pass is next. Each pass waits up to 5 minutes
  (`PRINTX_PASS_TIMEOUT`).
* Cancelling a job ends it cleanly on the printer.

## Web interface

`http://<host>:8631/` shows the printer status, the job being printed with its sweep
progress (and a cancel button), recent jobs, and the printer settings. Settings can be
changed from the computer running the app and through Home Assistant ingress; other devices
get a read-only view (`PRINTX_UI_ADMIN=any` allows everybody). No password needed.

Printer settings:

| Option | Values | |
|---|---|---|
| `printx-cartridge` | `black` (default), `color` | which cartridge is installed - the printer can't report it. Devices only offer colour printing when a tri-color cartridge is set |
| `printx-margins` | `trim` (default), `keep` | crop white page margins |
| `printx-size` | `actual` (default), `fit` | keep real size, or always use the full 180 mm |
| `printx-mode` | `handheld` (default), `a4kit` | sweep by hand, or the printer sits in the A4 kit (black only) |
| `printx-density` | `high` (default), `low` | A4 kit: high prints every line twice (darker, more even) |

## Build

Linux (Debian/Ubuntu):

```
sudo apt install libpappl-dev pkg-config build-essential
make && make test
```

macOS: `brew install pappl` then `make`. Windows: run it in WSL or as a container for now; a
native Windows build is being worked on. GitHub Actions builds every commit.

## Run

The Print X must be reachable: on its own Wi-Fi (`192.168.4.1`) or on your home network
after [printx-firmware](https://github.com/theNorr/printx-firmware).

```
./printx-printer-app server -o server-port=8631 &
./printx-printer-app add -d "Print X" -v printx://192.168.1.55 -m printx
```

Then pick the cartridge on `http://<host>:8631/`. `./printx-printer-app devices` scans the
local network (and the printer's own AP) for Print X printers; `PRINTX_HOSTS=192.168.1.55`
makes it check that address first.

The printer is then announced on the network and appears in the print dialogs of your
devices. Without DNS-SD (no Avahi), add it by URL: `ipp://<host>:8631/ipp/print/Print_X`.

Notes:

* PAPPL's generic admin pages are off. `PRINTX_PAPPL_WEB=1` turns them on for debugging
  (they replace the page above).
* State is saved in `~/.printx-printer-app.state` (`PRINTX_STATE_DIR` to change).
* `./printx-printer-app submit -d "Print X" picture.jpg` prints from the command line.

## Tests

`make test` checks the encoders against the PrinterX app's block patterns and round-trips
swaths. The encoders are byte-identical to the reference implementation `printx.py`
(compared on random swaths, mono and colour, both sweep directions). The application
passes the CUPS `ipptool` IPP Everywhere tests except one `uri-security-supported` count
check that depends on the PAPPL version.

## License

MIT, see [LICENSE](LICENSE). PAPPL is Apache-2.0.
