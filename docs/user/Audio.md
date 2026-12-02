# User Handbook - Audio

`PULSE_SERVER=none` forces cubeb to use ALSA.

## Audio renderer accuracy

The default-quality resampler uses a filter matched to the conversion ratio.
The renderer also preserves left and right channels in stereo circular-buffer
recordings and applies the light limiter's selected processing mode.
