#!/usr/bin/env bash
set -euo pipefail

: "${VERSION:?VERSION must contain the application version}"

STAGING_DIR=/workspace/package
PACKAGING_DIR=/workspace/deb-package

# Strip a leading "v" if the application version ever includes one.
UPSTREAM_VERSION="${VERSION#v}"
DEB_VERSION="${UPSTREAM_VERSION}-1ubuntu24.04"

dpkg --validate-version "$DEB_VERSION"

for binary in kerything kerythingd; do
    if [[ ! -x "$STAGING_DIR/usr/bin/$binary" ]]; then
        echo "Error: Missing staged executable: $binary" >&2
        exit 1
    fi
done

mkdir -p "$PACKAGING_DIR/debian/source"
cd "$PACKAGING_DIR"

cat > debian/control <<'EOF'
Source: kerything
Section: utils
Priority: optional
Maintainer: Reikooters <2471240+Reikooters@users.noreply.github.com>
Build-Depends: debhelper-compat (= 13)
Standards-Version: 4.6.2
Homepage: https://github.com/Reikooters/kerything
Rules-Requires-Root: no

Package: kerything-qt
Architecture: any
Depends: ${shlibs:Depends}, ${misc:Depends}, adduser, qt6-qpa-plugins, qt6-wayland
Provides: kerything
Conflicts: kerything
Description: Fast Linux file search application (Qt-only build)
 Kerything provides a graphical file search application and a privileged,
 socket-activated indexing daemon.
 .
 This build uses Qt without KDE Frameworks integration.
EOF

cat > debian/changelog <<EOF
kerything (${DEB_VERSION}) noble; urgency=medium

  * Build the Ubuntu 24.04 Qt-only release package.

 -- Reikooters <reikooters@users.noreply.github.com>  $(date -R)
EOF

printf '3.0 (native)\n' > debian/source/format

# These rules package the already-built CMake installation. The original
# source tree and application compilation remain outside this directory.
cat > debian/rules <<'EOF'
#!/usr/bin/make -f

%:
	dh $@

override_dh_auto_configure:
	:

override_dh_auto_build:
	:

override_dh_auto_test:
	:

override_dh_auto_install:
	mkdir -p debian/kerything-qt
	cp -a /workspace/package/. debian/kerything-qt/

override_dh_installsystemd:
	dh_installsystemd --no-enable --no-start

override_dh_shlibdeps:
	dh_shlibdeps -- -xkerything-qt
EOF

cat > debian/kerything-qt.postinst <<'EOF'
#!/bin/sh
set -e

if [ "$1" = configure ]; then
    if ! getent group kerything >/dev/null; then
        addgroup --system kerything
    fi
fi

#DEBHELPER#

exit 0
EOF

cat > debian/copyright <<'EOF'
Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/
Upstream-Name: Kerything
Source: https://github.com/Reikooters/kerything

Files: *
Copyright: 2026 Reikooters and contributors
License: GPL-3+
 This program is free software: you can redistribute it and/or modify
 it under the terms of the GNU General Public License as published by
 the Free Software Foundation, either version 3 of the License, or
 (at your option) any later version.
 .
 On Debian and Ubuntu systems, the full text of the GNU General Public
 License version 3 is available in /usr/share/common-licenses/GPL-3.
EOF

chmod 0755 debian/rules debian/kerything-qt.postinst

# Keep the application's existing license installation, and also provide
# Debian's conventional /usr/share/doc/<package>/copyright file.
fakeroot dh binary

ARCH="$(dpkg --print-architecture)"
ARTIFACT="kerything-qt_${DEB_VERSION}_${ARCH}.deb"
BUILT_PACKAGE="../$ARTIFACT"

test -f "$BUILT_PACKAGE"

dpkg-deb --info "$BUILT_PACKAGE"
dpkg-deb --contents "$BUILT_PACKAGE"

install -m 0644 "$BUILT_PACKAGE" "/out/$ARTIFACT"

echo "Built: $ARTIFACT"