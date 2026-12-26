# MT6293 early controller discovery

The MT6763 platform driver publishes a misc controller before it creates
WWAN ports. The plugin waits for that controller from startup, so the module
can load either before or after ModemManager.

Before opening `/dev/mt6293-md1`, discovery checks the root-owned character
device against the misc device number and its bound `mt6763-md1` platform
driver in sysfs. The opened descriptor must refer to the same node.
By default, NetworkManager must report both networking and WWAN enabled
before storage preparation and again before modem startup. An unavailable
NetworkManager defers startup. The kernel checks rfkill during both CHECK
and RUN.

Set `MM_MT6293_ENABLE=0` to disable the early controller. The explicit
value `networkmanager` selects the default policy. The value `1` enables
standalone operation without NetworkManager. Both retain controller and
storage checks. Other values, including an empty string, disable startup.

## Factory files and persistent state

The bootloader checks both trusted firmware images and prepares a bounded
factory snapshot in reserved memory. Linux exposes it as a 4 MiB read-only
NVMEM provider accessible to root. ModemManager looks for exactly one
provider whose sole DT compatible is `volla,yggdrasil-modem-files`.
Discovery retries if the provider has yet to appear. An ambiguous match,
unsafe permissions, bad format, missing verification flag or incorrect
SHA-256 digest prevents startup. The digest checks the archive's integrity.
Firmware and partition verification remain the bootloader's responsibility.

The worker holds an exclusive lock in the root-owned private directory
`mt6293` below ModemManager's state directory, normally
`/var/lib/ModemManager`. It validates the archive on each start and clears
the temporary buffer before RUN. The first import publishes a complete
`files` directory atomically. A private marker binds the imported state
to the factory identity records and sits outside the modem's drive roots.
Subsequent starts reuse the existing drives, preserving deletions and
local updates. A replacement archive alone does not update the on-disk
drives. The modem protocol exposes W and T read-only. Z, X, Y, V and U
are writable. Never copy a state directory between devices.

For systems with legacy OverlayFS upper directories, run the one-time
import offline under the same lock with ModemManager stopped. The import
requires root with CAP_SYS_ADMIN to see trusted overlay attributes and
CAP_DAC_OVERRIDE to read Android-owned files. The ordinary service keeps
its default capability set. The migration applies whiteouts and opaque
directories, copies the plain U drive, and preserves the original
directories. A partial published tree or failed migration prevents startup.
Inspect it offline before retrying. Keep factory contents, identity digests
and archive bytes out of diagnostic logs.

## SIM access and IMS

Each active SIM uses its own modem's primary AT port. The UICC backend
opens the application with `+CCHO`, encodes the logical channel in the
command class byte for `+CGLA`, and closes it with `+CCHC`. An empty
application ID selects the USIM from EF.DIR. The firmware confirms
selection without a response template. The caller handles APDU status
words and any GET RESPONSE requests.

The Gen93 IMS bearer puts the validated P-CSCF addresses in its
`Ip6Config` under `pcscf`. They follow network order and expire with
the bearer. IMS authentication and SIP run in the client.

For a lab session, set `MM_MTK_GEN93_MONITOR_VOICE=1` in the daemon's
environment before connecting the IMS bearer. This enables secondary
context and QCI checks. The log contains the bearer object path, flags,
counters and query result classes. The queries are off by default.
