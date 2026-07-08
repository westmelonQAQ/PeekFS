#!/bin/bash
set -e

BIN_DIR="$HOME/.local/bin"
BIN="$BIN_DIR/fs"

echo "=== PeekFS Install ==="

# 1. Create ~/.local/bin
mkdir -p "$BIN_DIR"

# 2. Copy binary
if [ -f "./fs" ]; then
    cp ./fs "$BIN"
elif [ -f "$(dirname "$0")/fs" ]; then
    cp "$(dirname "$0")/fs" "$BIN"
else
    echo "Error: fs binary not found. Place it next to this script or in current dir."
    echo "Download: curl -fsSL <url> -o fs && chmod +x fs"
    exit 1
fi

chmod +x "$BIN"
echo "  Installed: $BIN"

# 3. Add to PATH if needed
NEED_SOURCE=0
for rc in "$HOME/.bashrc" "$HOME/.zshrc" "$HOME/.profile"; do
    if [ -f "$rc" ]; then
        if ! grep -q '.local/bin' "$rc" 2>/dev/null; then
            echo 'export PATH="$HOME/.local/bin:$PATH"' >> "$rc"
            NEED_SOURCE=1
        fi
    fi
done

echo ""
echo "  Done! Open a new terminal and run:"
echo ""
echo "    fs --daemon    # start the background daemon"
echo "    fs cpp         # instant search!"
echo "    fs             # interactive TUI"
echo ""
if [ $NEED_SOURCE -eq 1 ]; then
    echo "  (or run: source ~/.bashrc)"
fi
