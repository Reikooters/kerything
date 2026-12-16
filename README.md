# Kerything 🔍

Kerything is a fast Linux file search application built with C++26 and Qt 6.

Inspired by the Windows utility "Everything" by Voidtools, Kerything bypasses standard directory crawling where possible by reading the **NTFS Master File Table (MFT)** or scanning **EXT4 inodes** directly. This allows it to quickly index Linux block devices which use these filesystems.

For other mounted filesystems, Kerything can use Linux filesystem APIs to build an index without requiring filesystem-specific low-level scanner support.

Search is powered by fast in-memory bigram and trigram indexes to provide real-time results as you type.

Kerything currently supports indexing:

- EXT4
- NTFS
- Btrfs (mounted subvolumes only)
- Other mounted Linux filesystems through the generic mounted filesystem scanner

Low-level offline (unmounted) scanning is currently available for:

- EXT4
- NTFS

The name is a nod to the iconic "Everything" utility, while the 'K' prefix follows the long-standing naming tradition of the KDE community.

*Kerything is a community project and is not affiliated with Voidtools.*

![Screenshot](assets/screenshots/screenshot-file-list.png)

## Desktop integration

Kerything can be built in two modes:

| Build mode       |                 CMake flag | Description                                                                                                                                                 |
|------------------|---------------------------:|-------------------------------------------------------------------------------------------------------------------------------------------------------------|
| KDE Frameworks 6 |  `-DKERYTHING_WITH_KF6=ON` | Recommended for KDE Plasma desktop users. Enables KDE integration such as richer file opening, “Show in File Manager”, “Open With”, and terminal launching. |
| Qt-only          | `-DKERYTHING_WITH_KF6=OFF` | Recommended for non-KDE desktops. Uses Qt and freedesktop-compatible fallbacks where possible.                                                              |

The KDE build is recommended if you are using KDE Plasma.

## Requirements

Kerything is designed for Linux systems using `systemd`.

The backend daemon uses `libudev` to monitor block device changes, such as devices
being created, removed, plugged in, unplugged, mounted, or unmounted. Because of
this, Kerything is intended for systemd-based Linux distributions.

Kerything consists of two executables:

- `kerything` — the graphical application
- `kerythingd` — the privileged backend daemon responsible for device discovery and indexing

Kerything also installs two systemd system units:

- `kerythingd.socket` — creates the local IPC socket and starts the daemon on demand
- `kerythingd.service` — runs the backend daemon when activated by the socket

The daemon is socket-activated. This means `kerythingd.service` does not need to
be enabled to start at boot. Instead, `kerythingd.socket` should be enabled. When
the GUI connects to `/run/kerythingd/kerythingd.sock`, systemd starts the daemon
automatically if it is not already running.

The daemon exits automatically after it has had no GUI clients connected for 30
seconds. The socket remains active, so the next GUI connection starts the daemon
again.

## Features

- **Blazing Fast Indexing:** Uses low-level disk partition scanning for EXT4 and NTFS where available.
- **Broader Filesystem Support:** Indexes other mounted Linux filesystems supported by the generic mounted scanner.
- **Offline Indexing:** Supports scanning NTFS and EXT4 partitions even when they are not mounted in Linux.
- **Instant Search:** Uses bigram and trigram indexes for real-time search results as you type.
- **Live Updates:** Tracks filesystem changes for mounted devices in real time using Linux `fanotify`, keeping the in-memory index updated. *(Note: filesystems mounted using `fuseblk` are not expected to work. See note below for more info.)*
- **Extension Filters:** Narrow searches by file extension using queries such as `ext:mp4` or `ext:wav;mp3`, or use saved filters from the Filter menu.
- **Preview Pane:** Optionally show a preview pane with thumbnails for images and videos, and file-type icons for other formats.
- **Full Unicode Support:** Search for filenames containing any UTF-8 character, including international scripts, emojis and symbols.
- **Zero Bloat:** Simple, lightning-fast keyword search. By foregoing file-content scanning and other complex patterns, Kerything stays lightweight and responsive.
- **Search Options:** Optionally perform case-sensitive matching, match whole words, or use regular expressions to search for filenames using queries such as `^holiday.*\.jpg$`.
- **Multithreaded:** Leverages oneTBB for parallel index generation and sorting.
- **Rich Context Actions:** Right-click menu integration to open, copy, or manage files directly from the results. *(Note: Most context actions are only available if the drive was mounted at the time it was scanned.)*
- **Drag-and-Drop Support:** Easily copy or attach files by dragging them from the search results into Dolphin or other applications. *(Note: Currently not supported for Flatpak or other sandboxed applications due to portal limitations.)*
- **Low Overhead:** The index is stored in memory with an emphasis on efficiency. By using string pooling (e.g., storing a folder path only once even if it contains thousands of files), Kerything maintains a surprisingly small memory footprint even for massive partitions.

### Native KDE Integration (Optional)

Kerything can be built with KDE Frameworks 6 for better integration on KDE Plasma desktops, including:

- Additional right-click context actions similar to Dolphin, such as "Open With", share, compress, and more.
- "Show in File Manager" not only opens the folder, but also directly highlights the selected file.
- Grouping files by MIME type when opening multiple files. For example, selecting 4 music files and 3 images and pressing Open can open the songs in your music player and the images in your image viewer.
- Better "Open Terminal Here" integration.
- The About box uses KDE Plasma's standard about box style.

### Live updates

Live filesystem updates are supported for mounted filesystems using
Linux `fanotify`. Kerything keeps indexed devices updated for common
operations such as creates, deletes, metadata changes, symlinks, and renames.

Live update watching is enabled for mounted filesystems by default, and can
be toggled via the device configuration dialog. Support depends on the
filesystem and mount driver.

Live updates for devices mounted using `fuseblk` are not expected to work,
including NTFS mounted using `ntfs-3g`. NTFS mounted using either `ntfs3`
or the newer `ntfs` driver added in Linux kernel version 7.1 have been tested
to work successfully.

Live updates currently require the filesystem to be mounted and are provided
by the privileged `kerythingd` daemon.

If the live update stream becomes unreliable, for example due to a fanotify
queue overflow or an unsupported edge case, Kerything may mark the index as
potentially stale and a full refresh can be performed by pressing F5.

### Adaptive EXT4 scanning

To improve indexing performance for EXT4 devices, Kerything scans in parallel
on SSDs, NVMe drives, and devices where rotational status cannot be determined.

Rotational drives use serial scanning, as parallelism typically provides little
or no benefit and may perform worse.

### Btrfs support

Kerything includes initial support for Btrfs filesystems. It indexes mounted Btrfs subvolumes, but currently treats subvolume boundaries as scan boundaries.

In practice, this means that if a mounted Btrfs filesystem contains a child subvolume which is not mounted, Kerything will not descend into that child subvolume through the parent mount.

For example, if `/mnt/my-btrfs-device/my-child-subvolume` is a child subvolume, scanning `/mnt/my-btrfs-device` will not include files inside `my-child-subvolume`. However, if that child subvolume were also mounted at `/mnt/my-btrfs-device-child`, Kerything will index it through `/mnt/my-btrfs-device-child`.

#### Live updates on Btrfs filesystems

For reliable live updates on typical desktop installations, Kerything may
create a private helper mount of the Btrfs filesystem root. This is needed because
many distributions mount only selected Btrfs subvolumes, such as `/@` and `/@home`,
while filesystem change monitoring works best when the daemon can watch from the
filesystem root.

The helper mount is created by `kerythingd` under:

```text
/run/kerythingd/btrfs-live/<device-id>
```

This mount is used only by the Kerything daemon for indexing and live-update
tracking. It is mounted read-only, with restricted options such as no-execute, and
is made private so it does not become part of your normal desktop mount layout.

Depending on how `kerythingd` was started, especially when using systemd socket
activation, this helper mount may not appear in ordinary user-session tools such
as `lsblk`. This is expected and is a result of systemd mount namespace isolation.
Kerything will clean up the helper mount when it is no longer needed.

#### Known limitations for Btrfs

- Only mounted Btrfs subvolumes are indexed.
- Subvolume boundaries are not crossed during scanning.
- If the same subvolume is reachable through multiple paths, not every path may appear in search results for the reason mentioned above.
- Multi-device Btrfs filesystems are not currently supported.

Btrfs support will continue to improve in future releases.

## Searching and filters

Kerything searches indexed file names as you type. Searches are case-insensitive
by default and use in-memory bigram and trigram indexes for fast matching where
possible. Search keywords of two characters or longer benefit from these indexes, while single-character keywords fall back to a linear scan.

### Extension filters

You can narrow results by file extension using `ext:`:

```text
ext:mp4
```

Multiple extensions can be separated with semicolons or commas:

```text
ext:wav;mp3
```

Extension filters can be combined with normal search terms:

```text
holiday ext:jpg;png
ubuntu ext:iso
```

The leading dot is optional, so these are equivalent:

```text
ext:mp4
ext:.mp4
```

Additionally, multiple uses of `ext:` are combined, so these are equivalent:

```text
ext:mp4 ext:mkv
ext:mp4;mkv
```

Extension matching is case-insensitive. For example, `ext:jpg` matches `.jpg`,
`.JPG`, and `.Jpg`.

#### Compound extensions

Compound extensions are supported. For example, both of the following can match
`archive.tar.gz`:

```text
ext:gz
ext:tar.gz
```

Use the final extension when you want all files ending in that last suffix:

```text
ext:gz
```

Use a compound extension when you want only files ending in the full suffix:

```text
ext:tar.gz
ext:tar.zst
```

The leading dot is optional for compound extensions too, so these are equivalent:

```text
ext:tar.gz
ext:.tar.gz
```

Compound extensions can include multiple extensions. For example, the following
can match `packagename.pkg.tar.zst`:

```text
ext:zst
ext:tar.zst
ext:pkg.tar.zst
```

> [!NOTE]
> Extension filters are based only on filename extensions. Kerything does not
> inspect file contents or perform MIME-type sniffing when filtering by
> extension.

### Size filters

You can narrow results by file size using `size:`.

Exact byte sizes can be written directly:

```text
size:2048
size:=2048
size:2048B
```

Comparison operators are supported:

```text
size:>1G
size:>=1G
size:<10M
size:<=10M
```

Ranges are inclusive:

```text
size:10M..100M
size:10M-100M
```

Open-ended ranges are also supported:

```text
size:10M..
size:..100M
size:10M-
size:-100M
```

Size units are case-insensitive. Kerything uses power-of-two units, so `1M`
means `1,048,576` bytes.

Supported units include:

```text
B
K, KB, KiB
M, MB, MiB
G, GB, GiB
T, TB, TiB
P, PB, PiB
```

For example, these are equivalent:

```text
size:>1g
size:>1G
size:>1GiB
```

Size filters apply to files only. Directories are excluded from size-filtered
results because Kerything displays the size of directories as `<DIR>` rather
than as byte sizes.

Size filters can be combined with normal search terms and other filters:

```text
holiday size:>10M ext:jpg;png
backup size:1G..10G
```

### Date Modified filters

You can narrow results by modification date using `modified:`:

```text
modified:today
modified:yesterday
modified:3h
modified:7d
modified:2026-01-01
modified:2026-01-01..2026-10-24
modified:2026-01-01-2026-10-24
```

The aliases `datemodified:` and `dm:` are also supported:

```text
datemodified:today
dm:3h
dm:7d
```

`today` means files modified since local midnight today. `yesterday` means files
modified from local midnight yesterday up to local midnight today.

A relative hour filter such as:

```text
modified:3h
```

means files modified within the last 3 hours.

A relative day filter such as:

```text
modified:7d
```

means files modified since local midnight 7 days ago.

Date-only searches match the whole local day:

```text
modified:2026-10-24
```

Date ranges are inclusive from the user's perspective:

```text
modified:2026-01-01..2026-10-24
modified:2026-01-01-2026-10-24
```

This matches files modified from `2026-01-01 00:00:00` local time up to, but not
including, `2026-10-25 00:00:00` local time.

Open-ended date ranges are also supported:

```text
modified:2026-01-01..
modified:..2026-10-24
```

> [!NOTE]
> Open-ended date ranges must use `..`, not `-`. These are **not** supported:
>
> ```text
> modified:2026-01-01-
> modified:-2026-10-24
> ```
>
> This avoids ambiguity because ISO dates already contain hyphens.

Modified date filters apply to both files and folders.

Date filters can be combined with normal search terms and other filters:

```text
report modified:today
notes modified:3h
invoice modified:7d ext:pdf
holiday modified:2026-01-01..2026-10-24 size:>5M
```

### Saved filters

The **Filter** menu provides reusable filter presets such as Audio, Images,
Videos, Documents, Archives, and Code. Selecting a filter narrows the current
search without changing the text in the search box.

For example, selecting **Filter → Images** and searching for:

```text
holiday
```
searches for image files matching `holiday`.

Filters can be edited from:

```text
Filter → Manage Filters...
```
or:

```text
Settings → Configure Kerything... → Filters
```

Saved filters are stored as query fragments. For example, an Images filter may
contain:

```text
ext:apng;avif;bmp;gif;heic;heif;ico;jpeg;jpg;jxl;png;svg;tif;tiff;webp
```

Custom filters can be added, duplicated, removed, or restored to the default
presets.

Optionally, macros can be assigned to filters. Macros let you type a keyword
followed by a colon, such as `audio:`, directly in the search box to apply
that filter to the search query.

Filter queries can reference macros for other filters to include them in the filter.
This is useful for creating complex filter queries that combine multiple filters.
For example, a filter called "Dragonforce Songs" could use the query:

```text
dragonforce audio:
```

When the search is performed, this would expand to `dragonforce ext:mp3;wav;flac;...`. 

Attempting to create a filter which uses macros that create self or circular
references (`a` references `b` references `c` references `a`) will raise an error. 

### Folder filter

You can narrow results to only folders using `folder:`, or any of the below aliases:

```text
folder:
folders:
type:folder
type:folders
```

### Files filter

You can narrow results to only files using `file:`, or any of the below aliases:

```text
file:
files:
type:file
type:files
```

## Keyboard Shortcuts

The following keyboard shortcuts are available in Kerything:

| Shortcut                                  | Action                                                                    |
|:------------------------------------------|:--------------------------------------------------------------------------|
| `Ctrl + L` or `Alt + D` or `Ctrl + F`     | Focus search bar and select all text                                      |
| `Esc`                                     | Focus search bar and clear all text                                       |
| `Ctrl + Esc` or `Shift + Alt + Backspace` | Focus search bar and clear all text, active filter, and search options    |
| `Ctrl + I`                                | Toggle case-sensitive filename matching                                   |
| `Ctrl + B`                                | Toggle whole-word filename matching                                       |
| `Ctrl + R`                                | Toggle regex                                                              |
| `Alt + P`                                 | Toggle preview pane                                                       |
| `Down / Up`                               | Move focus from search bar to the results table                           |
| `Return`                                  | Open selected file(s) with default applications                           |
| `Ctrl + Return`                           | Open the folder containing the selected file                              |
| `Ctrl + C`                                | Copy selected file(s) to clipboard (for pasting into another application) |
| `Ctrl + Shift + C`                        | Copy selected file(s) file name(s) to clipboard                           |
| `Ctrl + Alt + C`                          | Copy selected file(s) full absolute path(s) to clipboard                  |
| `Alt + Shift + F4`                        | Open your default terminal in the folder of the selected file             |
| `F5`                                      | Refresh indexes                                                           |
| `Ctrl + N`                                | Open a new window                                                         |
| `Ctrl + W`                                | Close window                                                              |
| `Ctrl + Shift + ,`                        | Open preferences                                                          |
| `Ctrl + Q`                                | Exit the application (closes all windows)                                 |

## Building and Installation

Kerything can be installed in three ways:

- using the included Arch Linux `PKGBUILD`
- building a Fedora RPM from the included spec file
- installing the prebuilt Ubuntu 24.04 Qt-only release tarball
- building and installing manually with CMake

After installing, complete the applicable setup steps so the GUI can talk to
the privileged backend daemon. The Fedora steps are included below; other
installations use [Post-install setup](#post-install-setup).

### Upgrading

If you already have Kerything installed, before upgrading:

1. Close the GUI application first. If you update while the GUI is open, the
   socket may re-activate the daemon during installation.
2. Stop both the daemon service and socket before installing the new build:

```bash
sudo systemctl stop kerythingd.service
sudo systemctl stop kerythingd.socket
sudo rm -rf /run/kerythingd
```

After installing the new version, reload systemd and start the socket again:

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now kerythingd.socket
```

---

### Fedora RPM

The RPM includes both the GUI and its systemd socket-activated daemon. The
build script makes the KDE Frameworks 6 variant by default, `--qt-only` builds
the non-KDE variant. Build on the Fedora release where you intend to install.

```bash
sudo dnf install rpm-build dnf-plugins-core
sudo dnf builddep packaging/local/fedora-rpm/kerything.spec

./packaging/local/fedora-rpm/build-fedora-rpm.sh
```

For the Qt-only variant:

```bash
sudo dnf install rpm-build dnf-plugins-core
sudo dnf builddep --without kf6 packaging/local/fedora-rpm/kerything.spec

./packaging/local/fedora-rpm/build-fedora-rpm.sh --qt-only
```

The build script reads the version from the spec file, archives tracked and
uncommitted, unignored files from the current checkout, and puts the RPM in
`releases/`. The packages are named `kerything` and `kerything-qt`, respectively.
They install the same binaries, so remove one before installing the other.
Install build dependencies only once per Fedora installation.

The RPM creates the `kerything` system group. It does not grant users access
to the privileged daemon or enable its socket automatically. To finish setup:

```bash
sudo usermod -aG kerything "$USER"
sudo systemctl enable --now kerythingd.socket
```

Log out and back in for the new group membership to take effect. Only enable
`kerythingd.socket`; systemd starts the service when the GUI connects.

### Arch Linux

For Arch Linux there are two installation options. You can either install the KDE
Frameworks 6 build using the included PKGBUILD, or you can manually build and
install either the KF6 or Qt-only builds using CMake.

The KDE Frameworks 6 build is recommended for KDE Plasma desktop users. The
Qt-only build is recommended for non-KDE desktops.

### Installing the KDE Frameworks 6 build from the included PKGBUILD

If you already have Kerything installed, see [Upgrading](#upgrading) first.

```bash
# Clone the repository
git clone --branch v2.9.0 --depth 1 https://github.com/Reikooters/kerything.git

# Enter the source code directory
cd kerything

# Build and install the package
makepkg -si -f -c
```

This builds Kerything with KDE Frameworks 6 integration enabled.

After installation, complete [Post-install setup](#post-install-setup).

### Building manually on Arch Linux using CMake

If you already have Kerything installed, see [Upgrading](#upgrading) first.

### KDE Frameworks 6 build

Recommended for KDE Plasma users.

This includes the KDE dependencies and uses the `-DKERYTHING_WITH_KF6=ON`
build flag.

```bash
# Install dependencies
sudo pacman -S --needed \
  base-devel \
  cmake \
  extra-cmake-modules \
  pkgconf \
  qt6-base \
  onetbb \
  e2fsprogs \
  re2 \
  util-linux-libs \
  systemd-libs \
  kcoreaddons \
  ki18n \
  kio \
  kxmlgui

# Clone the repository
git clone --branch v2.9.0 --depth 1 https://github.com/Reikooters/kerything.git

# Enter the source code directory
cd kerything

# Build and install
cmake -B build -S . \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DKERYTHING_WITH_KF6=ON

cmake --build build --parallel
sudo cmake --install build
```

After installation, complete [Post-install setup](#post-install-setup).

> [!IMPORTANT]
> Use `-DCMAKE_BUILD_TYPE=Release` for normal use. Debug builds are significantly
> slower and are intended for development only.

### Qt-only build

Recommended for non-KDE desktops.

This excludes the KDE dependencies and uses the `-DKERYTHING_WITH_KF6=OFF`
build flag.

```bash
sudo pacman -S --needed \
  base-devel \
  cmake \
  pkgconf \
  qt6-base \
  onetbb \
  e2fsprogs \
  re2 \
  util-linux-libs \
  systemd-libs

# Clone the repository
git clone --branch v2.9.0 --depth 1 https://github.com/Reikooters/kerything.git

# Enter the source code directory
cd kerything

cmake -B build -S . \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DKERYTHING_WITH_KF6=OFF

cmake --build build --parallel
sudo cmake --install build
```

After installation, complete [Post-install setup](#post-install-setup).

> [!IMPORTANT]
> Use `-DCMAKE_BUILD_TYPE=Release` for normal use. Debug builds are significantly
> slower and are intended for development only.

### Ubuntu 24.04 — prebuilt Qt-only release

A prebuilt Qt-only tarball is available for Ubuntu 24.04 on Intel/AMD 64-bit
systems (`amd64`). This build does not require KDE Frameworks and is suitable
for GNOME and other non-KDE desktops.

The tarball includes the GUI, backend daemon, and systemd units. It is not a
self-contained bundle or a `.deb` package: runtime dependencies and post-install
setup must be handled separately.

If you already have Kerything installed, see [Upgrading](#upgrading) first.
Do not install this tarball over another package-managed installation of
Kerything.

#### Install runtime dependencies

```bash
sudo apt update
sudo apt install \
  libtbb12 \
  libqt6widgets6t64 \
  libqt6network6t64 \
  libre2-10 \
  qt6-qpa-plugins \
  qt6-wayland
```

APT installs the required Qt Core and GUI dependencies automatically.
The platform plugin packages provide support for X11/Xorg and Wayland sessions.

#### Download and install

Download `kerything-qt-v2.9.0-ubuntu24.04-amd64.tar.gz` from the
[GitHub releases page](https://github.com/Reikooters/kerything/releases).

From the directory containing the downloaded archive, run:

```bash
sudo tar --extract --gzip \
  --file=kerything-qt-v2.9.0-ubuntu24.04-amd64.tar.gz \
  --directory=/ \
  --no-same-owner \
  --no-overwrite-dir \
  --keep-directory-symlink
```

> [!IMPORTANT]
> Keep these extraction options. They avoid restoring the build user's ownership,
> preserve existing directory permissions and ownership, and preserve directory
> symlinks such as Ubuntu's `/lib` symlink.
>
> Only extract release archives you trust: this command installs files into
> system directories with administrator privileges.

After installation, complete [Post-install setup](#post-install-setup),
including creating the access group and refreshing your login session.

#### Troubleshooting

Check for missing shared libraries:

```bash
ldd /usr/bin/kerything | grep 'not found'
ldd /usr/bin/kerythingd | grep 'not found'
```

No output means no missing linked libraries were detected. Qt platform plugins
are loaded separately, so this check does not verify them.

For socket or daemon startup problems:

```bash
systemctl status kerythingd.socket kerythingd.service --no-pager -l
sudo journalctl -u kerythingd.service -b --no-pager
```

This artifact targets Ubuntu 24.04. Compatibility with other Ubuntu releases
is yet to be tested.

---

### Building on other distributions

Install the equivalent development packages using your package manager for:

- CMake
- a C++26-capable compiler
- Qt 6 Core, Widgets, and Network
- oneTBB
- e2fsprogs development files, including `ext2fs` and `com_err`
- re2
- util-linux development files, including `blkid` and `mount`
- libudev development files
- libsystemd development files
- pkg-config / pkgconf

For KDE Frameworks 6 integration, also install the development packages for:

- Extra CMake Modules
- KF6 CoreAddons
- KF6 I18n
- KF6 KIO
- KF6 XmlGui

Clone the repo:

```bash
# Clone the repository
git clone --branch v2.9.0 --depth 1 https://github.com/Reikooters/kerything.git

# Enter the source code directory
cd kerything
```

Then build either the KDE version:

```bash
cmake -B build -S . \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DKERYTHING_WITH_KF6=ON

cmake --build build --parallel
sudo cmake --install build
```

Or the Qt-only version:

```bash
cmake -B build -S . \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DKERYTHING_WITH_KF6=OFF

cmake --build build --parallel
sudo cmake --install build
```

After installation, complete [Post-install setup](#post-install-setup).

> [!IMPORTANT]
> Use `-DCMAKE_BUILD_TYPE=Release` for normal use. Debug builds are significantly
> slower and are intended for development only.

## Post-install setup

Kerything uses a privileged backend daemon for low-level device access. The GUI
talks to the daemon over a Unix socket at:

```text
/run/kerythingd/kerythingd.sock
```

Access to this socket is controlled by the `kerything` group. Create the group,
add your user to it, reload systemd, and enable the socket unit:

```bash
sudo groupadd -r kerything
sudo usermod -aG kerything "$USER"
sudo systemctl daemon-reload
sudo systemctl enable --now kerythingd.socket
```

Restart your computer, or log out and back in, for the group change to take
effect.

If you are upgrading and already created the group and assigned your user
to it in the past, you don't need to reboot, but you still need to perform
the steps to reload systemd and enable the socket unit using the commands
above.

> [!IMPORTANT]
> Enable `kerythingd.socket`, not `kerythingd.service`. The service is started
> automatically by systemd when the GUI connects to the socket.

After installing and refreshing your login session, launch Kerything from your
application menu or run:

```bash
kerything
```

On first run, Kerything will ask which detected devices you want to index.

## systemd unit installation directory

By default, Kerything installs its systemd system units to:

```text
${CMAKE_INSTALL_LIBDIR}/systemd/system
```

With `-DCMAKE_INSTALL_PREFIX=/usr`, this is usually:

```text
/usr/lib/systemd/system
```

Some distributions use a different systemd system unit directory, such as:

```text
/lib/systemd/system
```

or:

```text
/usr/local/lib/systemd/system
```

You can override the unit installation directory with:

```bash
-DKERYTHING_SYSTEMD_SYSTEM_UNIT_DIR=/path/to/systemd/system
```

For example:

```bash
cmake -B build -S . \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DKERYTHING_SYSTEMD_SYSTEM_UNIT_DIR=/usr/lib/systemd/system \
  -DKERYTHING_WITH_KF6=ON
```

After installing changed systemd units, reload systemd:

```bash
sudo systemctl daemon-reload
```

## Socket permissions and daemon activation

Kerything uses systemd socket activation.

The GUI does not start the daemon directly and should not need administrator
authentication during normal use. Instead:

1. systemd creates `/run/kerythingd/kerythingd.sock`
2. the socket is owned by `root:kerything`
3. members of the `kerything` group can connect to it
4. connecting to the socket starts `kerythingd.service` on demand

If you did not already do this during setup, create the `kerything` group and add
your user to it:

```bash
sudo groupadd -r kerything
sudo usermod -aG kerything "$USER"
```

Restart your computer, or log out and back in, for the group change to take effect.

Then enable and start the socket:

```bash
sudo systemctl enable --now kerythingd.socket
```

Check the socket status with:

```bash
systemctl status kerythingd.socket
```

Check the daemon status with:

```bash
systemctl status kerythingd.service
```

It is normal for `kerythingd.service` to be inactive when the GUI is not running.
The socket should remain active.

## Uninstalling

To uninstall, first close the GUI
application. Then stop the daemon and socket:

```bash
sudo systemctl stop kerythingd.service
sudo systemctl stop kerythingd.socket
sudo rm -rf /run/kerythingd
```

### If installed manually with CMake

From the same build directory used to install Kerything, run:

```bash
sudo cmake --build build --target uninstall
sudo systemctl daemon-reload
```

### If installed on Arch Linux using makepkg

If you installed Kerything using the included `PKGBUILD`, uninstall it with:

```bash
sudo pacman -Runs kerything
sudo systemctl daemon-reload
```

### If installed using the Ubuntu release tarball

Disable the socket and remove the installed application files:

```bash
sudo systemctl disable kerythingd.socket

sudo rm -f \
  /usr/bin/kerything \
  /usr/bin/kerythingd \
  /usr/lib/systemd/system/kerythingd.socket \
  /usr/lib/systemd/system/kerythingd.service \
  /usr/share/applications/net.reikooters.kerything.desktop \
  /usr/share/icons/hicolor/16x16/apps/kerything.png \
  /usr/share/icons/hicolor/32x32/apps/kerything.png \
  /usr/share/icons/hicolor/48x48/apps/kerything.png \
  /usr/share/icons/hicolor/256x256/apps/kerything.png \
  /usr/share/licenses/kerything/LICENSE

sudo systemctl daemon-reload
```

Do not remove shared directories such as `/usr/bin`, `/usr/lib/systemd/system`,
or `/usr/share/icons`.

Runtime dependencies installed through APT are left installed. See
[Optional cleanup](#optional-cleanup) for removing preferences or group access.

### Optional cleanup

Package removal does not necessarily remove local user data, preferences,
or the `kerything` group.

If you no longer want the access group, you can remove your user from it or remove
the group entirely. Only do this if no other local installation of Kerything uses
it:

```bash
sudo gpasswd -d "$USER" kerything
sudo groupdel kerything
```

You may need to log out and back in for group membership changes to be fully
reflected in your session.

To remove the preferences file:

```bash
rm ~/.config/Reikooters/Kerything.conf
```

## Development daemon usage

For development, you can run `kerythingd` manually instead of through systemd.
When no systemd socket is passed to the daemon, it falls back to creating and
listening on `/run/kerythingd/kerythingd.sock` itself.

The daemon still needs sufficient privileges to inspect block devices and create
the socket under `/run`, so development runs commonly require root privileges:

```bash
sudo ./build/kerythingd
```

Make sure the systemd socket is stopped first, otherwise the socket path may
already be in use:

```bash
sudo systemctl stop kerythingd.service
sudo systemctl stop kerythingd.socket
```

When switching back to normal installed usage:

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now kerythingd.socket
```

### Manual live update test checklist

For development, live updates can be tested with a mounted filesystem,
including a loop device.

A loop device formatted as EXT4 could be created like so:

```bash
IMG="$HOME/kerything-test/ext4-test.img"
MNT="/mnt/kerything-test"

mkdir -p "$(dirname "$IMG")"
truncate -s 256M "$IMG"

mkfs.ext4 -F -L KERYTEST "$IMG"

LOOPDEV="$(sudo losetup --find --show "$IMG")"
echo "Loop device: $LOOPDEV"

sudo mkdir -p "$MNT"
sudo mount "$LOOPDEV" "$MNT"

echo "Mounted at: $MNT"
findmnt "$MNT"
```

And later removed with:

```bash
sudo umount $MNT
sudo losetup -d $LOOPDEV
```

After indexing the mounted device in Kerything, verify:

```bash
# Create file
sudo touch /mnt/kerything-test/live-file.txt

# Modify file metadata/content
sudo sh -c 'echo hello >> /mnt/kerything-test/live-file.txt'

# Rename file
sudo mv /mnt/kerything-test/live-file.txt /mnt/kerything-test/live-file-renamed.txt

# Delete file
sudo rm /mnt/kerything-test/live-file-renamed.txt

# Create directory and children
sudo mkdir /mnt/kerything-test/live-dir
sudo touch /mnt/kerything-test/live-dir/a.txt
sudo touch /mnt/kerything-test/live-dir/b.txt

# Rename directory with children
sudo mv /mnt/kerything-test/live-dir /mnt/kerything-test/live-dir-renamed

# Recursive delete
sudo rm -r /mnt/kerything-test/live-dir-renamed

# Symlink
sudo ln -s /mnt/kerything-test /mnt/kerything-test/live-symlink
sudo rm /mnt/kerything-test/live-symlink
```

Expected behavior:

- New files and folders appear without pressing F5.
- Modified size and timestamp update immediately.
- Renamed files and directories update without losing children.
- Deleted files and recursive directory contents disappear.
- Symlinks are shown with symlink icon and metadata.
- If a live update stream becomes unreliable, Kerything warns that the index may be stale.

#### Same-directory rapid rename

```bash
sudo touch /mnt/kerything-test/a.txt
sudo mv /mnt/kerything-test/a.txt /mnt/kerything-test/b.txt
sudo mv /mnt/kerything-test/b.txt /mnt/kerything-test/c.txt
```

Expected:

- `a.txt` gone
- `b.txt` gone
- `c.txt` present

#### Cross-directory move

```bash
sudo mkdir -p /mnt/kerything-test/one /mnt/kerything-test/two
sudo touch /mnt/kerything-test/one/move-me.txt
sudo mv /mnt/kerything-test/one/move-me.txt /mnt/kerything-test/two/move-me.txt
```

Expected:

- `one` and `two` directories created
- `move-me.txt` exists under `two` directory, not under `one` directory

#### Directory move with children

```bash
sudo mkdir -p /mnt/kerything-test/parent/sub
sudo touch /mnt/kerything-test/parent/sub/child.txt
sudo mv /mnt/kerything-test/parent /mnt/kerything-test/parent-renamed
```

Expected:

- `child.txt` still appears
- its containing path resolves under `parent-renamed/sub`

#### Hard link behavior

```bash
sudo touch /mnt/kerything-test/original-hardlink.txt
sudo ln /mnt/kerything-test/original-hardlink.txt /mnt/kerything-test/second-hardlink.txt
```

Expected:

- Both `original-hardlink.txt` and `second-hardlink.txt` should appear

```bash
sudo rm /mnt/kerything-test/second-hardlink.txt
```

Expected:

- Only `second-hardlink.txt` should disappear
- `original-hardlink.txt` should remain

```bash
sudo rm /mnt/kerything-test/second-hardlink.txt
```

Expected:

- `original-hardlink.txt` should disappear

#### Live file growing

```bash
sudo sh -c 'for i in $(seq 1 10000); do echo "$i" >> /mnt/kerything-test/live-growing.txt; done'
```

#### Stress test batching and overflow behavior

Generate many creates/deletes:

```bash
sudo mkdir -p /mnt/kerything-test/stress
sudo sh -c 'for i in $(seq 1 10000); do touch /mnt/kerything-test/stress/file-$i.txt; done'
sudo sh -c 'for i in $(seq 1 10000); do rm /mnt/kerything-test/stress/file-$i.txt; done'
```

Expected:

- `stress` folder should appear
- `file-{number|` files should appear then all disappear

#### Stress test creating and deleting a folder with many files

> [!WARNING]
> This test writes to your home directory.

```bash
TESTROOT="$HOME/kerything-delete-test"
rm -rf "$TESTROOT"
mkdir -p "$TESTROOT/wide"

for i in $(seq 1 10000); do
  : > "$TESTROOT/wide/file-$i.tmp"
done

sync
sleep 5

time rm -rf "$TESTROOT/wide"
```

### Useful commands while testing

Test CPU utilization:

```bash
pidstat -p "$(pidof kerything),$(pidof kerythingd)" 1
```

List loop devices:

```bash
losetup -a
```

Show block devices:

```bash
lsblk -f
```

Watch mount changes:

```bash
findmnt --poll
```

Watch udev events:

```bash
udevadm monitor --kernel --udev --subsystem-match=block
```

## Build options

### KDE integration

Enable KDE Frameworks 6 integration:

```bash
-DKERYTHING_WITH_KF6=ON
```

Disable KDE Frameworks 6 integration and use the Qt-only fallback implementation:

```bash
-DKERYTHING_WITH_KF6=OFF
```

When no flag is specified, it defaults to `ON`.

### Verbose logging

Verbose logging is disabled by default.

To enable verbose console logging for debugging, add:

```bash
-DKERYTHING_ENABLE_LOGGING=ON
```

For example:

```bash
cmake -B build -S . \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DKERYTHING_WITH_KF6=ON \
  -DKERYTHING_ENABLE_LOGGING=ON

cmake --build build --parallel
```

## Contributing

Contributions are welcome! Whether it's bug reports, feature requests, or code:

1. Fork the repository.
2. Create your feature branch (`git checkout -b feature/AmazingFeature`).
3. Commit your changes (`git commit -m 'Add some AmazingFeature'`).
4. Push to the branch (`git push origin feature/AmazingFeature`).
5. Open a Pull Request.

## Future Plans

- **Additional Quality of Life Improvements:** Enhancing user experience and usability with additional searching and filtering options.
- **Live Update Expansion:** Improve live updates with more advanced recovery behavior.
- **Additional Low-Level Scanning Support:** Expanding low-level and offline file scanning support to other file systems such as Btrfs and F2FS.

## Credits

### Code Contributors

Thanks to the following people who have contributed code to Kerything:

- [@derickso](https://github.com/derickso)
  - Added the preview pane, which shows thumbnails for images and videos, and file-type icons for other formats.
  - Added the current search query to the window title.
- [@VitroidFPV](https://github.com/VitroidFPV)
  - Added RPM builds for Fedora.

### Third-party Libraries

Kerything makes use of the following open-source libraries and frameworks:

- **[Qt](https://www.qt.io/):** Cross-platform application framework used for the GUI, IPC, and core application functionality.
- **[KDE Frameworks](https://develop.kde.org/products/frameworks/):** Optional KDE integration for file actions, application launching, file manager integration, and desktop behavior.
- **[oneTBB](https://github.com/oneapi-src/oneTBB):** Intel's oneAPI Threading Building Blocks library for parallelism.
- **[e2fsprogs](https://github.com/tytso/e2fsprogs):** Linux filesystem tools and libraries used for EXT4 support.
- **[re2](https://github.com/google/re2):** Provides regular expression support.
- **[util-linux](https://github.com/util-linux/util-linux):** Provides libraries such as `blkid` and `mount` used for block device and mount information.
- **[systemd / libudev](https://github.com/systemd/systemd):** Used by the daemon to monitor block device changes.
- **[utfcpp](https://github.com/nemtrif/utfcpp):** A simple, portable and lightweight library for handling UTF-8 encoded strings in C++.

### Community Thanks

Special thanks to the following people for reporting bugs, suggesting features and improvements, and helping make this project better:

- [@lc-guy](https://github.com/lc-guy)
  - Suggested Btrfs filesystem support. Kerything has a dedicated Btrfs scanner which is currently a work in progress.
  - Identified issue with NTFS scanner not cancelling when it should.
  - Suggested tray icon feature.
  - Suggested search typing delay and hide results when the search query is empty features.
  - Suggested highlighting the search bar when raising a Kerything window when running Kerything with "Create a new window when running Kerything" disabled.
- [@antonmeleshkevich](https://github.com/antonmeleshkevich)
  - Suggested support for desktops other than KDE Plasma. This led to the Qt-only build of Kerything without KDE dependencies.
- [@derickso](https://github.com/derickso)
  - Suggested support for filters, along with a number of filter-related enhancements.
  - Identified issue with NTFS scanner missing files/folders during scanning under certain conditions.
  - Contributed the preview pane feature.
  - Contributed the search-query window title feature.
- [@progalt-pfo](https://github.com/progalt-pfo)
  - Suggested F2FS filesystem support. Kerything does not yet have a dedicated scanner for F2FS, but this led to the development of a generic filesystem scanner which broadened support to other filesystems besides EXT4 and NTFS.
- [@KaMyKaSii](https://github.com/KaMyKaSii)
  - Suggested support for regular expressions.
- [@seonhwa17kim](https://github.com/seonhwa17kim)
  - Identified issue with regex search returning fewer matches than it should.
- [@VitroidFPV](https://github.com/VitroidFPV)
  - Contributed RPM builds for Fedora.
- [@wolframs](https://github.com/wolframs)
  - Suggested fix for GUI freeze during bursts of live updates.

## License

This project is licensed under the **GPL-3.0-or-later** License. See the [LICENSE](LICENSE) file for details.
