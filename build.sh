#!/bin/sh

#set -x

# You probably will need to change this
OPENWRT_PATH="../openwrt"

# This is most likely okay but you might need to adjust it
COMPILER_PATH=$(find $OPENWRT_PATH/staging_dir \
    -maxdepth 1 -type d \
    -name '*_gcc-*_musl' \
    | sort -V | tail -n1)

# This should be fine
LINUX_PATH=$(readlink -f $(echo $OPENWRT_PATH/build_dir/target-mips_24kc_musl/linux-econet_en751221/linux-* | tr ' ' '\n' | grep -E '/linux-[0-9.]*$'))

CROSS_COMPILE="$COMPILER_PATH/bin/mips-openwrt-linux-musl-"

# STAGING_DIR doesn't do anything but it stops a warning from the compiler wrapper
make \
	STAGING_DIR=$(readlink -f .) \
	CROSS_COMPILE=$CROSS_COMPILE \
	ARCH=mips \
	-C "$LINUX_PATH" \
	M=$PWD \
	${@:-modules}
