#!/usr/bin/env bash
set -euo pipefail

echo "=== AirpWin Linux (armhf / ARMv7) - Fase 2: AirPlay Audio + Video (DRM/KMS) ==="

sudo apt-get update
sudo apt-get install -y \
    build-essential cmake pkg-config git \
    libavahi-client-dev libasound2-dev libdrm-dev \
    libssl-dev libplist-dev \
    libavcodec-dev libavutil-dev libswresample-dev libswscale-dev

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(dirname "$SCRIPT_DIR")"

cmake -S "$ROOT_DIR/linux" -B "$ROOT_DIR/build-linux" -DCMAKE_BUILD_TYPE=Release
cmake --build "$ROOT_DIR/build-linux" -j"$(nproc)"

sudo install -m 0755 "$ROOT_DIR/build-linux/airpwin-audio" /usr/local/bin/airpwin-audio

sudo tee /etc/systemd/system/airpwin-audio.service >/dev/null <<'EOF'
[Unit]
Description=AirpWin AirPlay Audio Receiver (ALSA + Avahi)
After=network-online.target avahi-daemon.service sound.target
Wants=network-online.target avahi-daemon.service

[Service]
ExecStart=/usr/local/bin/airpwin-audio --name AirpWin-Box --port 7000
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF

sudo systemctl daemon-reload
sudo systemctl enable airpwin-audio.service
sudo systemctl restart airpwin-audio.service

echo ""
echo "=== Instalado y corriendo ==="
echo "Ver logs: sudo journalctl -u airpwin-audio -f"
