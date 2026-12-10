#!/bin/bash

set -u
set -e
set -x

mv ${TARGET_DIR}/etc/aawgd.conf ${BINARIES_DIR}/aawgd.conf
ln -sf /boot/aawgd.conf ${TARGET_DIR}/etc/aawgd.conf

rm -rf ${TARGET_DIR}/etc/dropbear
ln -sf /persist/dropbear ${TARGET_DIR}/etc/dropbear

rm -f ${TARGET_DIR}/etc/init.d/S50crond

source board/raspberrypi/post-build.sh
