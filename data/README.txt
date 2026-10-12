Place files, images, and short videos in this directory, then run ./x.sh build.
The package builder mirrors the directory tree into /data inside Emuru.

The build automatically creates display-sized PPM sidecars for PNG/JPEG/WebP
images and bounded RGB565 EMV sidecars for MP4/MOV/MKV/WebM/AVI videos. Originals
are preserved. In Emuru, run `view /data/name.png` or `play /data/name.mp4`.

Bundled demonstration:
  view /data/emuru-demo.png
  play /data/emuru-demo.mp4

See MEDIA-CREDITS.txt for the source and Creative Commons attribution.
