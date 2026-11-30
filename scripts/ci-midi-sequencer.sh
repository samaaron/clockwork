#!/usr/bin/env bash
# Give a Linux CI job an ALSA sequencer, so the MIDI device cases
# (test/MidiTestPort.h) make a port of their own and run, rather than skip.
# A runner's kernel may not have snd-seq loaded, or installed (the kernel's
# extra modules package has it), and the runner's user must be able to open
# /dev/snd/seq.
#
# Then it sets CLOCKWORK_REQUIRE_MIDI for the job's later steps: from there a
# MIDI device case that cannot make its port fails instead of skipping, so a
# runner that loses its sequencer turns the job red instead of quietly testing
# less. (Until 29 Nov 2026 no job had a port, and the case that checks MIDI
# clock reaches one warned and passed on every runner.)
set -euo pipefail

if [ ! -e /dev/snd/seq ]; then
    if ! sudo modprobe snd-seq 2>/dev/null; then
        sudo apt-get install -y "linux-modules-extra-$(uname -r)"
        sudo modprobe snd-seq
    fi
fi
sudo chmod a+rw /dev/snd/seq
ls -l /dev/snd/seq
echo "CLOCKWORK_REQUIRE_MIDI=1" >> "$GITHUB_ENV"
