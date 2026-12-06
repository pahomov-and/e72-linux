#!/bin/sh
# SPDX-License-Identifier: MIT
# e72-audio-start.sh: ALSA through the modem DSP (needs the modem runtime running): the loopback card,
# the ACodec clock and e72-audiod. Log: /tmp/e72-audiod.log. Development script.
D=/card/linux/cell
for m in soundcore snd snd-timer snd-pcm; do
	grep -q "^$(echo $m | tr - _) " /proc/modules || insmod "$D/snd/$m.ko" || exit 1
done
grep -q '^snd_aloop ' /proc/modules || insmod "$D/snd/snd-aloop.ko" id=Loopback pcm_substreams=1 coherent_buffers=1 || exit 1
grep -q '^rapuyama_acodec_clock ' /proc/modules || insmod "$D/snd/rapuyama-acodec-clock.ko"
pidof e72-audiod > /dev/null && { echo "e72-audiod already runs"; exit 0; }
setsid "$D/e72-audiod" > /tmp/e72-audiod.log 2>&1 < /dev/null &
sleep 1
cat /tmp/e72-audiod.log
