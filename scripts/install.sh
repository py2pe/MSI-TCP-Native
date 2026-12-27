#!/usr/bin/env bash
set -Eeuo pipefail

# Fresh Debian/Ubuntu install. Does not touch EEPROM or start any SDR.
PREFIX="${PREFIX:-/opt/msi-sdr}"
UPSTREAM="https://github.com/BertoldVdb/libmirisdr-6.git"
UPSTREAM_REF="${LIBMIRISDR_REF:-main}"
WITH_SYSTEMD=0
INSTALL_DEPS=1

for arg in "$@"; do
  case "$arg" in
    --with-systemd) WITH_SYSTEMD=1 ;;
    --skip-apt) INSTALL_DEPS=0 ;;
    -h|--help) echo "Usage: sudo bash scripts/install.sh [--with-systemd] [--skip-apt]"; exit 0 ;;
    *) echo "Unknown option: $arg" >&2; exit 2 ;;
  esac
done

if [[ $EUID -ne 0 ]]; then echo 'Run with sudo/root.' >&2; exit 1; fi
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

if [[ $INSTALL_DEPS -eq 1 ]]; then
  apt-get update
  DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    build-essential cmake git pkg-config libusb-1.0-0-dev ca-certificates
fi

mkdir -p "$PREFIX"/{src,bin,runtime} /etc/msi-tcp
if [[ ! -d "$PREFIX/src/libmirisdr-6/.git" ]]; then
  if [[ -e "$PREFIX/src/libmirisdr-6" ]]; then
    echo 'Refusing to overwrite existing libmirisdr-6 directory.' >&2; exit 1
  fi
  git clone "$UPSTREAM" "$PREFIX/src/libmirisdr-6"
fi

if ! git -C "$PREFIX/src/libmirisdr-6" diff --quiet || \
   ! git -C "$PREFIX/src/libmirisdr-6" diff --cached --quiet; then
  echo 'Uncommitted upstream checkout changes. Aborting.' >&2; exit 1
fi

git -C "$PREFIX/src/libmirisdr-6" fetch --tags origin
git -C "$PREFIX/src/libmirisdr-6" checkout "$UPSTREAM_REF"
cmake -S "$PREFIX/src/libmirisdr-6" -B "$PREFIX/src/libmirisdr-6/build" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$PREFIX/runtime" \
  -DCMAKE_INSTALL_LIBDIR=lib \
  -DENABLE_SOAPY=OFF
cmake --build "$PREFIX/src/libmirisdr-6/build" -j "$(nproc)"
cmake --install "$PREFIX/src/libmirisdr-6/build"

if [[ ! -f "$PREFIX/runtime/include/mirisdr.h" || ! -e "$PREFIX/runtime/lib/libmirisdr.so" ]]; then
  echo 'libmirisdr install paths not found.' >&2; exit 1
fi

install -m 0644 "$HERE/src/msi_tcp_native.c" "$PREFIX/src/msi_tcp_native.c"
cc -O3 -Wall -Wextra -std=c11 \
  -I"$PREFIX/runtime/include" "$HERE/src/msi_tcp_native.c" \
  -L"$PREFIX/runtime/lib" -Wl,-rpath,"$PREFIX/runtime/lib" \
  -lmirisdr -lpthread -lm -o "$PREFIX/bin/msi_tcp_native_v02"
chmod 0755 "$PREFIX/bin/msi_tcp_native_v02"

for band in 40m 11m 10m; do
  if [[ ! -e "/etc/msi-tcp/${band}.conf" ]]; then
    install -m 0644 "$HERE/config/${band}.conf" "/etc/msi-tcp/${band}.conf"
  else
    echo "Keeping existing config: /etc/msi-tcp/${band}.conf"
  fi
done

if [[ $WITH_SYSTEMD -eq 1 ]]; then
  install -m 0644 "$HERE/systemd/msi-tcp@.service" /etc/systemd/system/msi-tcp@.service
  systemctl daemon-reload
  echo 'systemd unit installed, NOT started or enabled.'
fi

echo 'Install complete. No receivers or services started.'
"$PREFIX/bin/msi_tcp_native_v02" -h
ldd "$PREFIX/bin/msi_tcp_native_v02" | grep libmirisdr || true
