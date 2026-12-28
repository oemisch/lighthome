#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p build/host-rules
if command -v pkg-config >/dev/null && pkg-config --exists openssl; then
    read -r -a flags <<< "$(pkg-config --cflags --libs openssl)"
elif command -v brew >/dev/null && prefix="$(brew --prefix openssl@3)" && [[ -f "$prefix/include/openssl/evp.h" ]]; then
    flags=(-I"$prefix/include" -L"$prefix/lib" -lcrypto)
else
    echo "Install OpenSSL development headers (libssl-dev or openssl@3) for the independent vault host test." >&2
    exit 1
fi
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I tests/mock_vault_sdk tests/vault_test.c "${flags[@]}" -o build/host-rules/vault-test
build/host-rules/vault-test
