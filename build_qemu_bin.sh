#!/bin/bash

ENV="esp32-c3-devkitm-1"
BUILD_DIR=".pio/build/$ENV"

echo "Łączenie plików binarnych dla środowiska: $ENV..."

# Zmiany: --chip esp32c3 oraz offset bootloadera na 0x0000
esptool --chip esp32c3 merge-bin -o merged_flash.bin --flash-mode dio --flash-freq 40m --flash-size 4MB \
0x0000 $BUILD_DIR/bootloader.bin \
0x8000 $BUILD_DIR/partitions.bin \
0x10000 $BUILD_DIR/firmware.bin

echo "Uruchamianie QEMU..."
# Zmiany: qemu-system-riscv32 zamiast xtensa oraz -machine esp32c3
qemu-system-riscv32 -nographic -machine esp32c3 -drive file=merged_flash.bin,if=mtd,format=rawx