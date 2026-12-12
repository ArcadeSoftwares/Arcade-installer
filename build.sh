#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"

case "${1:-}" in
  --run)
    command -v pkg-config >/dev/null || { echo "pkg-config is required" >&2; exit 1; }
    mkdir -p build/tmp
    export TMPDIR="$PWD/build/tmp"
    cc -pipe -Wall -Wextra -O2 main.c -o build/arcade-installer $(pkg-config --cflags --libs gtk4 libadwaita-1 gio-unix-2.0)
    exec ./build/arcade-installer
    ;;
  --build)
    out="arcade-installer-ui.tar.xz"
    tar -cJf "$out" --exclude=.git --exclude="$out" main.c build.sh assets/arcade-installer.png
    echo "Built $out"
    ;;
  --install)
    command -v pkg-config >/dev/null || { echo "pkg-config is required" >&2; exit 1; }
    command -v sudo >/dev/null || { echo "sudo is required for system installation" >&2; exit 1; }
    echo "Removing previous Arcade Installer Python installation..."
    sudo rm -rf /opt/arcade-installer
    sudo rm -f \
      /usr/bin/arcade-installer \
      /usr/share/icons/hicolor/256x256/apps/arcade-installer.png \
      /usr/share/applications/arcade-installer.desktop \
      /usr/local/bin/arcade-installer \
      /usr/local/share/arcade-installer/arcade-installer \
      /usr/local/share/arcade-installer/arcade-installer.png \
      /usr/local/share/applications/arcade-installer.desktop \
      /usr/local/share/applications/com.arcade.Installer.desktop \
      /usr/local/share/icons/hicolor/256x256/apps/arcade-installer.png
    rm -f \
      "$HOME/.local/bin/arcade-installer" \
      "$HOME/.local/share/applications/arcade-installer.desktop" \
      "$HOME/.local/share/icons/hicolor/256x256/apps/arcade-installer.png"
    mkdir -p build/tmp
    export TMPDIR="$PWD/build/tmp"
    cc -pipe -Wall -Wextra -O2 \
      main.c -o build/arcade-installer $(pkg-config --cflags --libs gtk4 libadwaita-1 gio-unix-2.0)
    sudo install -Dm755 build/arcade-installer /usr/local/bin/arcade-installer
    sudo install -Dm644 assets/arcade-installer.png /usr/local/share/icons/hicolor/256x256/apps/arcade-installer.png
    if [ -f /usr/share/icons/hicolor/index.theme ]; then
      sudo install -Dm644 /usr/share/icons/hicolor/index.theme /usr/local/share/icons/hicolor/index.theme
    fi
    sudo install -Dm644 /dev/stdin /usr/local/share/applications/com.arcade.Installer.desktop <<'EOF'
[Desktop Entry]
Type=Application
Name=Arcade Installer
Comment=Install applications
Exec=/usr/local/bin/arcade-installer %f
TryExec=/usr/local/bin/arcade-installer
Icon=arcade-installer
Terminal=false
Categories=System;Utility;
StartupNotify=true
StartupWMClass=com.arcade.Installer
MimeType=application/vnd.debian.binary-package;application/x-deb;application/x-rpm;
EOF
    if command -v update-desktop-database >/dev/null; then
      sudo update-desktop-database /usr/local/share/applications || true
    fi
    if [ -f /usr/local/share/icons/hicolor/index.theme ] && command -v gtk-update-icon-cache >/dev/null; then
      sudo gtk-update-icon-cache -q /usr/local/share/icons/hicolor || true
    fi
    echo "Installed Arcade Installer system-wide."
    ;;
  *)
    echo "Usage: $0 --run | --build | --install" >&2
    exit 2
    ;;
esac
