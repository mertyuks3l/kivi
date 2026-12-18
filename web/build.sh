#!/bin/sh
# Build the browser demo: kivi's core compiled to WebAssembly, inlined into
# one self-contained web/dist/index.html.
#
# Needs Zig (for its clang and WASI libc): `pip install ziglang` or
# https://ziglang.org/download/. Set ZIGCC to use another wasm32-wasi compiler.
set -eu
cd "$(dirname "$0")/.."
ZIGCC=${ZIGCC:-"python3 -m ziglang cc"}
mkdir -p web/dist
$ZIGCC --target=wasm32-wasi -mexec-model=reactor -std=c11 -D_GNU_SOURCE \
    -D_WASI_EMULATED_SIGNAL -D_WASI_EMULATED_GETPID -Os -s -Wall -Wextra \
    -o web/dist/kivi.wasm \
    src/buf.c src/commands.c src/db.c src/dict.c src/list.c src/mem.c \
    src/object.c src/resp.c src/siphash.c src/util.c web/kivi_wasm.c \
    -lwasi-emulated-signal -lwasi-emulated-getpid
python3 - <<'PY'
import base64
page = open("web/index.html").read()
js = open("web/kivi.js").read()
wasm = base64.b64encode(open("web/dist/kivi.wasm", "rb").read()).decode()
assert "/*KIVI_JS*/" in page and "__KIVI_WASM_BASE64__" in page
page = page.replace("/*KIVI_JS*/", js).replace("__KIVI_WASM_BASE64__", wasm)
open("web/dist/index.html", "w").write(page)
PY
echo "built web/dist/index.html ($(wc -c < web/dist/index.html) bytes)"
