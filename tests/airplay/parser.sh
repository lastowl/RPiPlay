#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"${CC:-cc}" -O2 -Ilib -Ilib/llhttp tests/airplay/parser.c lib/http_request.c lib/llhttp/*.c -o "$tmp/parser"
"$tmp/parser"
