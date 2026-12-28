#!/bin/sh
# builds the freestanding MIPS binary with the mini-kernel toolchain image
cd "$(dirname "$0")" && docker run --rm --network none -v "$PWD":/w tivo-kbuild:gcc-4.8.3 sh -c "cd /w && /opt/toolchains/gcc-4.8.3/bin/mipsel-linux-gcc -std=gnu99 -Os -march=mips32 -msoft-float -mno-abicalls -fno-pic -G0 -static -nostdlib -ffreestanding -fno-builtin -Wall -o avrt avrt.c -Wl,-e,__start && chown $(id -u):$(id -g) avrt"
