#!/bin/sh
# Download the Miyoo Mini cross compiler (about 270 MB, x86-64 Linux only).
set -e
cd "$(dirname "$0")/.."
URL=https://github.com/shauninman/miyoomini-toolchain-buildroot/releases/download/v0.0.3/miyoomini-toolchain.tar.xz
SHA=e158b6ebde0c933ecd57b36760fb8602fad4176a09fb61559dc7bcffe6624f2e
mkdir -p toolchain
[ -f toolchain/tc.tar.xz ] || { curl -fL -o toolchain/tc.part "$URL"; mv toolchain/tc.part toolchain/tc.tar.xz; }
echo "$SHA  toolchain/tc.tar.xz" | sha256sum -c -
tar -xf toolchain/tc.tar.xz -C toolchain
echo "Toolchain ready in toolchain/miyoomini-toolchain"
