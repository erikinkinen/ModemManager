# MT6293 early controller discovery

The MT6763 platform driver publishes a misc controller before it creates
WWAN ports. The plugin waits for that controller from startup, so the module
can load either before or after ModemManager.

The optional service drop-in must grant ModemManager a private
`RuntimeDirectory=mt6293` with `RuntimeDirectoryMode=0700`. Automatic startup
requires both an exact `/run/mt6293` entry in systemd's `RUNTIME_DIRECTORY`
list and an existing root-owned directory with that mode. A leftover directory
or the separate `/run/mt6293-ims` entry alone leaves startup disabled.

Before opening `/dev/mt6293-md1`, discovery checks the root-owned character
device against the misc device number and its bound `mt6763-md1` platform
driver in sysfs. The opened descriptor must refer to the same node.
NetworkManager must report both networking and WWAN enabled before storage
preparation and again before modem startup. An unavailable NetworkManager
defers startup. The kernel checks rfkill during both CHECK and RUN.

The service needs mount and network administration capabilities plus
`CAP_CHOWN` and `CAP_DAC_OVERRIDE` for overlay copy-up. Keep system files
protected and grant write access to the private runtime and state directories.
The worker checks the firmware and partition layout, mounts factory filesystems
read-only without journal replay in a private namespace, and keeps mutable state
under `/var/lib/ModemManager/mt6293`.

An explicit `MM_MT6293_ENABLE` overrides automatic discovery. Set it to `0`
to disable the early controller. Legacy setups can use `networkmanager` to
request the controller directly while following saved WWAN policy, or `1`
for standalone operation without NetworkManager. Both still require the kernel
and storage checks. Other values, including an empty string, disable startup.
