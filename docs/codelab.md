# Codelab: QNX SDP 8.0 headless install and QEMU boot on Linux

A practical walkthrough from a real headless setup: no GUI, no target
board, just a Linux host, the free QNX Everywhere non-commercial
licence, and QEMU. Every step below was actually run to build and boot
the Deadline Guardian project.

## 1. Get the licence

1. Create a myQNX account and request the QNX Everywhere
   non-commercial licence at <https://www.qnx.com/getqnx>.
2. In the myQNX License Manager, accept and deploy the licence to your
   account email. The product shows as "QNX SDP 8.0 - Perpetual -
   Developer License - Non-Commercial Single-User License" with status
   Deployed. Allow up to an hour for it to appear.

## 2. Install QNX Software Center (headless)

Download the Linux installer from the QNX download site
(`qnx-setup-2.0.4-202501021438-linux.run`, about 100 MB; verify the MD5
shown on the download page), then run it without a GUI:

```sh
chmod +x qnx-setup-*.run
./qnx-setup-*.run --nox11 -- -y -d -t ~/qnx/sdp
```

`-y` agrees to the licence terms, `-d` disables auto-start, `-t` sets
the install path. The command-line tool lands at
`~/qnx/sdp/qnxsoftwarecenter/qnxsoftwarecenter_clt`.

## 3. Activate the licence from the command line

The CLI needs your myQNX credentials in an options file. Create it
locally with your own account details, owner-only from the start
(`umask 077` before creating it, then `chmod 600 options_file`), keep
it outside any checkout and outside synced or backed-up folders, never
commit or share it, and delete it as soon as installation finishes —
whether it succeeds, fails, or is interrupted. Its format is four lines:
`-myqnx.user`, your account email, `-myqnx.password`, and your
password — typed by you into the local file only, never pasted into
chat, issues, or source control.

Then sync and activate:

```sh
cd ~/qnx
./sdp/qnxsoftwarecenter/qnxsoftwarecenter_clt @options_file -syncLicenseKeys -activateAll
```

Expected output ends with the licence key marked `Activated` for
"QNX Software Development Platform 8.0". If install later fails with
"License key is not activated", this step was skipped — run it and
retry. Note: the licence file is stored under `~/.qnx/license/`; if
`qcc` still says "You don't have a valid license", check that the
`licenses` file exists in the home directory of the user running the
compiler.

## 4. Install SDP 8.0

```sh
./sdp/qnxsoftwarecenter/qnxsoftwarecenter_clt @options_file \
  -cleanInstall -installBaseline com.qnx.qnx800 \
  -destination ~/qnx/qnx800
```

This downloads several GB. Verify:

```sh
source ~/qnx/qnx800/qnxsdp-env.sh
qcc -V        # lists 12.2.0 gcc_ntox86_64 / gcc_ntoaarch64le targets
printf '#include <stdio.h>\nint main(void){printf("hello\\n");}\n' > hello.c
qcc -Vgcc_ntox86_64 -o hello hello.c
file hello    # QNX x86-64 ELF, interpreter /usr/lib/ldqnx-64.so.2
```

Delete the options file now; the licence stays activated.

## 5. Build a bootable QEMU image with mkqnximage

Install QEMU (`qemu-system-x86_64`), then:

```sh
mkdir vm && cd vm
source ~/qnx/qnx800/qnxsdp-env.sh
mkqnximage --boot-mode=qemu --noprompt
```

This produces `output/ifs.bin` and `output/disk-qemu.vmdk`. To embed
your own binary, add a line to `local/snippets/ifs_files.custom`:

```text
/usr/bin/hello=/path/to/hello
```

and rebuild with `mkqnximage --boot-mode=qemu --clean --noprompt`.

## 6. Boot it

```sh
qemu-system-x86_64 -cpu max -smp 2 -m 2048 -nographic \
  -kernel output/ifs.bin \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -serial mon:stdio
```

You should reach a shell on the serial console:

```text
Startup complete
QNX noname 8.0.0 x86pc x86_64
# uname -a
QNX localhost 8.0.0 x86pc x86_64
```

Booting the raw disk image alone can stall at "Booting from Hard
Disk..."; passing the IFS with `-kernel` is the reliable path for the
mkqnximage QEMU layout. Networking inside the guest needs host bridge
setup; the serial console is enough for development and demos.

## Build Deadline Guardian itself

Clone and build with the SDP environment sourced:

```sh
git clone https://github.com/rwnliwan/deadline-guardian
cd deadline-guardian
source ~/qnx/qnx800/qnxsdp-env.sh
make
```

Embed `./deadline_guardian` into your QNX image (for mkqnximage, add it
via `local/snippets/ifs_files.custom`, rebuild with `--clean`), boot as
in step 6, then run the supervisor. It spawns the resource manager, sensor, watchdog, alarm
and load processes itself:

```sh
deadline_guardian supervisor            # realtime mode
deadline_guardian supervisor --control  # control mode (misses)
deadline_guardian supervisor --kill-at 20  # kill sensor+watchdog mid-run
```

Read the dashboard bottom-up: the verdict line `DEADLINE MISS: 0` is
the result the demo is built around; misses are counted, not prevented. Above it, `decision delay` is the persistence window that
suppresses nuisance alarms (forward only after 20 low SpO2 samples
are observed, about two seconds at 10 Hz, and
hr >= 95), and `delivery deadline` is the 50 ms demo measurement
target after an alarm is decided — measured from the deciding
sample's timestamp, not from entry to the decision branch — with
last/worst response and headroom. Forwarded alarms update the local
dashboard state. The watchdog is independent of the alarm; the
sensor is not, because without fresh samples there is nothing new
to decide on. In
control mode the alarm requests a lower FIFO priority below the
load, and in the recorded control run that is where the misses
appeared — same application, same load, lower FIFO priority for the alarm.

## Troubleshooting checklist

- "License key is not activated" -> run `-syncLicenseKeys -activateAll`.
- `qcc` says no valid licence -> `licenses` file must be in
  `~/.qnx/license/` for the compiling user.
- Image does not boot -> use `-kernel output/ifs.bin`, not disk-only.
- Binary missing on target -> check `local/snippets/ifs_files.custom`
  and rebuild with `--clean`.

