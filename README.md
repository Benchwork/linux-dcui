# linux-dcui

A small Linux console in the style of the classic VMware ESXi yellow-and-gray direct console. It is a single C11 program linked against libc, ncurses, and PAM. System stats are read from procfs, sysfs, and libc. The program does not shell out to collect them.
<img width="1193" height="731" alt="image" src="https://github.com/user-attachments/assets/8bb6341f-7f3e-4b5f-b090-5b24cc783101" />

The first CPU and throughput samples read `n/a`. The next one-second tick fills them in from the counters.

## Requirements

- Linux
- gcc
- ncurses development headers

Debian or Ubuntu:

```bash
sudo apt install build-essential libncurses-dev libpam0g-dev
```

Fedora:

```bash
sudo dnf install gcc ncurses-devel pam-devel
```

Arch:

```bash
sudo pacman -S gcc ncurses pam
```

## Build

```bash
make
```

The makefile uses `gcc -std=c11 -Wall -Wextra -Os` and links with `-s -lncurses -lpam`. It also disables stack protection, CET endbr, and unwind tables, and links with LTO, `--gc-sections`, and `-no-pie` so the stripped file stays small. Check the size with:

```bash
wc -c linux-dcui
```

A stripped build on Debian 13 x86-64 is about 48 KB. The network form and the three configuration backends are most of that.

Run it in a terminal that is at least 80x23:

```bash
./linux-dcui
```

<img width="1218" height="732" alt="image" src="https://github.com/user-attachments/assets/c2035eba-e787-4653-a962-c10b9c225129" />
The yellow screen is visible without a login. After five minutes with no key it switches to black and white for one minute, then the screen turns off until any key wakes it. That key does not open a menu. F2 and F12 ask for an administrator username and password first, the same way the ESXi DCUI does. The login name starts as `root`. `root`, and members of the `sudo` or `wheel` group, are accepted when the password matches that account. Esc on the login screen returns to the dashboard. Esc from a menu logs out; the next F2 or F12 asks again.

There is no key on the dashboard that drops to a shell. Ctrl+C does not exit. After login, System Customization lists Drop to local shell under View System Logs. Troubleshooting Options can turn on the tty1 console for the next reboot, and can exit the program.

## Keys

- `F2` asks for a login, then opens System Customization. `F2` again, or `Esc`, closes it.
<img width="677" height="245" alt="image" src="https://github.com/user-attachments/assets/8b0ac21f-19ef-463f-ae78-6594a92a6637" />
<img width="697" height="334" alt="image" src="https://github.com/user-attachments/assets/df969b48-b42f-4066-9fc2-c9105d703775" />

- `F12` asks for a login, then opens Power Options. `Esc` cancels.
<img width="588" height="246" alt="image" src="https://github.com/user-attachments/assets/d4367e00-ae6c-4d23-9b00-d527ae254468" />

- On the dashboard, Up and Down scroll the interface list when Status says more are below. Page Up, Page Down, Home, and End move by more than one.
- On the login screen, Tab or Up/Down moves between Login Name and Password. Enter submits. Esc cancels.
- Inside a menu, Up/Down moves, Enter selects, `Esc` goes back one level.
- Configure Hostname writes `/etc/hostname` and a matching `/etc/hosts` line for the management address.
- Configure Root Password sets the `root` account. The Proxmox web UI logs in as `root`.
- In the network form, Tab moves between fields. Left/Right changes the interface or DHCP/Static. Enter asks for confirmation, then applies.
- In the log viewer, Up/Down and Page Up/Page Down scroll.
- `q` inside a menu closes that menu. It does nothing on the dashboard.

Some terminal emulators capture F12. On a real Linux virtual console the key is delivered to ncurses.

## Debian package

Build on Debian or Ubuntu (the container used for this tree produces an amd64 package):

```bash
sudo apt install build-essential debhelper libncurses-dev libpam0g-dev
dpkg-buildpackage -us -uc -b
```

The package is written in the parent directory as `linux-dcui_1.0.8_amd64.deb`. It is built on Debian 12 so it installs on Proxmox VE 8 and on Proxmox VE 9. On the machine you want to test:

```bash
sudo apt install ./linux-dcui_1.0.8_amd64.deb
linux-dcui
```

That installs `/usr/bin/linux-dcui` and does not take over tty1. The sample drop-in is `/usr/share/linux-dcui/getty@tty1.service.d/override.conf`.

## Install from a git checkout

```bash
sudo make install
```

This copies:

- `/usr/local/bin/linux-dcui`
- `/usr/local/share/linux-dcui/getty@tty1.service.d/override.conf`

Install the binary as root, mode `755`. `/usr/local/bin` should not be writable by untrusted users. The getty unit runs the program as root.

## Replace tty1

Do this only when you still have another way in: SSH, or a second virtual console.

```bash
sudo mkdir -p /etc/systemd/system/getty@tty1.service.d
sudo cp getty@tty1.service.d/override.conf \
    /etc/systemd/system/getty@tty1.service.d/override.conf
sudo systemctl daemon-reload
sudo systemctl restart getty@tty1
```

The drop-in clears `ExecStart` and starts linux-dcui instead of agetty. The same switch is under Troubleshooting Options as Enable DCUI at startup. It takes effect on the next reboot. Disable DCUI at startup puts the login prompt back on the reboot after that.

On that tty1 console, Exit opens a login prompt. Logging out brings linux-dcui back. A crash does the same, because the unit uses `Restart=always`.

Switch to another console with Ctrl+Alt+F2 (or F3, and so on) before you rely on tty1.

To restore agetty:

```bash
sudo rm /etc/systemd/system/getty@tty1.service.d/override.conf
sudo systemctl daemon-reload
sudo systemctl restart getty@tty1
```

If the screen is left in a bad state, run `reset` from another terminal.

## Network changes

F2 → Configure Management Network writes the live configuration through the first backend it can use:

1. On a Proxmox VE host, ifupdown is used even if NetworkManager is also present. The management address is updated inside the existing `iface` stanza, so `bridge-ports`, bond, and VLAN lines stay. `ifreload -a` loads that file. `ifdown` is not used on a bridge, because that drops guest ports. A physical NIC that is listed in `bridge-ports` is refused; the address belongs on the bridge, usually `vmbr0`. DHCP on a bridge is refused.
2. NetworkManager, when `NetworkManager` is active and `nmcli` exists.
3. systemd-networkd, when `systemd-networkd` is active and `networkctl` exists. The program writes `/etc/systemd/network/00-dcui-<iface>.network` and reconfigures the device. A `.network` file that sorts earlier can still win the match.
4. ifupdown, when `/etc/network/interfaces` exists and `ifup` exists. The previous file is saved as `/etc/network/interfaces.dcui.bak`. If `ifreload` or `ifup` fails, that backup is restored.

Proxmox VE 8.4 through 9.3 also needs the hostname to resolve to the management address. Configure Hostname writes `/etc/hostname` and `/etc/hosts`. A single-label name is allowed only after a confirmation, because the API expects a fully qualified name. If `/etc/pve/corosync.conf` or `/etc/corosync/corosync.conf` exists, the console warns that Proxmox does not support renaming a node or changing its management address after the cluster is created.

The dashboard shows the Proxmox VE version and `https://<management-ip>:8006` when `pve-manager` is installed. Restart Management Services restarts `pveproxy`, `pvedaemon`, and `pvestatd`. On a normal Linux host those units are absent and the action reports that. Test Management Network also checks that port 8006 accepts a local connection on a Proxmox host.

DHCP or static IPv4, netmask, gateway, and one DNS server can be set. The address fields are checked before anything is written. Interface names are limited to a safe character set and are passed as exec arguments, not through a shell.

Restart Management Network bounces the primary interface (the one that owns the default route). Test Management Network pings that gateway, `1.1.1.1`, and `8.8.8.8`.

## Safety

- F12 runs `systemctl reboot` or `systemctl poweroff`. Those take effect immediately. If `systemctl` is missing, the program tries `reboot` or `poweroff`.
- Network apply and network restart change a live interface. On a remote-only host that can drop your session. This UI is meant for the local console.
- Troubleshooting can enable or disable `ssh.service` or `sshd.service`, enable linux-dcui on tty1 for the next reboot, and exit linux-dcui. Drop to local shell, on the System Customization menu, opens `/bin/bash`. Type `exit` to return. The shell is given its own foreground process group so the console program is restored afterward.
- Logs come from `journalctl -n 100` when that binary exists, otherwise the tail of `/var/log/syslog` or `/var/log/messages`.
- `endwin()` runs on exit, and before the interactive shell, so the terminal is put back.
- Below 80x23 the screen shows a resize warning and does not open the menus.
- SELinux or AppArmor can still block log reads or network changes. The status dialog shows the command's exit text when that happens.
