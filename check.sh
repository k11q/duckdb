#!/bin/sh
# Everything that must pass before a commit. It downloads DuckDB into `.duckdb` the first time, unless
# `DUCKDB_LIBRARY` is the path of its library.
set -eu
cd "$(dirname "$0")"

version=2.0.1
if [ -z "${DUCKDB_LIBRARY:-}" ]; then
    export DUCKDB_LIBRARY="$PWD/.duckdb/libduckdb.dylib"
    if [ ! -e "$DUCKDB_LIBRARY" ]; then
        case "$(uname -m)" in
            arm64) arch=arm64 sum=d71e4800350f1135bc3f80a2e5cbcc01e199ca03759edf5a376db308b514b341 ;;
            *) arch=amd64 sum=e12f174ef01575590ec6e27a5d475308680a9e15292691623d9848c0fc5a9ba8 ;;
        esac
        mkdir -p .duckdb
        curl -fL -o .duckdb/duckdb.tar.gz "https://github.com/duckdb/duckdb/releases/download/v$version/duckdb-shared-libs-osx-$arch.tar.gz"
        echo "$sum  .duckdb/duckdb.tar.gz" | shasum -a 256 -c -
        tar -xzf .duckdb/duckdb.tar.gz -C .duckdb libduckdb.dylib
        rm .duckdb/duckdb.tar.gz
    fi
fi

# Libraries that must be refused.
export DUCKDB_STUBS="$PWD/.duckdb/stubs"
mkdir -p "$DUCKDB_STUBS"
cc -dynamiclib -DVERSION='"v1.4.0"' -o "$DUCKDB_STUBS/old.dylib" testdata/stub.c
cc -dynamiclib -DVERSION='"v2.0.9"' -o "$DUCKDB_STUBS/empty.dylib" testdata/stub.c

# A file that another program holds.
export DUCKDB_HELD="$PWD/.duckdb/held.db"
cc -o .duckdb/hold testdata/hold.c
mkfifo .duckdb/ready 2>/dev/null || true
.duckdb/hold "$DUCKDB_HELD" > .duckdb/ready &
trap 'kill $!' EXIT
read -r _ < .duckdb/ready

blood check
blood lint
blood test "$@"
