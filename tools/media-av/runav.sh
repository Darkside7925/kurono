#!/bin/bash
# runav.sh TAG SECS "kernel args" - one alpine boot with the wav-capture audio rig
W=$HOME/kw/scratch/media_av
export KERNEL=${KERNEL:-$HOME/kurono/.claude/worktrees/media-av-e528f1/build/kurono_base.elf}
export BASE=${BASE:-$W/base_media.img}
export QX="-device intel-hda -device hda-output,audiodev=snd -audiodev wav,id=snd,path=$W/$1.wav ${QX2:-}"
cd $HOME/kw/scratch/selfhost
./run.sh $1 $2 "kurono.vmlog=1 kurono.vaudio.trace=1 kurono.gui.run=\"vm term\" $3" > $W/$1.out 2>&1
