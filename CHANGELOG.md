# Changelog

## 1.0.0

First public version.

* Records the audio reaching the effect to a stereo 44.1 kHz WAV file, 16-bit (dithered) or 32-bit float.
* Files go to `<drive>/Recordings/<NAME>/16bit` or `/32bit`, numbered per folder, never overwritten.
  The name folders are created when the plugin starts.
* Big STOP / REC buttons, live timer (keeps counting past one hour), file name selector, bitrate buttons.
* Bitrate and name are locked (greyed out) while recording.
* Shows the folder and file name of the take, and the free space of the drive (same units as the MPC).
* Stops cleanly when the drive is full or at the 4 GB WAV limit; the file stays playable.
* Light on the CPU: the audio thread only copies samples, all file work is on a separate thread.
