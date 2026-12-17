## Building the tarball file

```bash
./packaging/podman/ubuntu-tarball/build-ubuntu-tarball.sh --rebuild-image
```

## Installation instructions using tarball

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

Download `kerything-qt-v2.10.0-ubuntu24.04-amd64.tar.gz` from the
[GitHub releases page](https://github.com/Reikooters/kerything/releases).

From the directory containing the downloaded archive, run:

```bash
sudo tar --extract --gzip \
  --file=kerything-qt-v2.10.0-ubuntu24.04-amd64.tar.gz \
  --directory=/ \
  --no-same-owner \
  --no-overwrite-dir \
  --keep-directory-symlink
```

> [!IMPORTANT]
> Keep these extraction options. They avoid restoring the build user's ownership,
> preserve existing directory permissions and ownership, and preserve directory
> symlinks such as Ubuntu's `/lib` symlink.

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

## Uninstalling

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