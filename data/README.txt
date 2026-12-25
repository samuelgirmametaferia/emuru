Place files, images, and short videos in this directory, then run ./x.sh build.
The package builder mirrors the directory tree into /data inside Emuru.

The build automatically creates display-sized PPM sidecars for PNG/JPEG/WebP
images and bounded RGB565 EMV sidecars for MP4/MOV/MKV/WebM/AVI videos. Originals
are preserved. In Emuru, run `view /data/name.png` or `play /data/name.mp4`.

Bundled demonstration:
  view /data/emuru-demo.png
  play /data/emuru-demo.mp4

Credits

emuru-demo.mp4 and emuru-demo.png are a four-second excerpt and poster derived
from Big Buck Bunny (c) 2008 Blender Foundation.

Source repository:
https://github.com/chthomos/video-media-samples

Original work:
https://www.bigbuckbunny.org/

Big Buck Bunny is licensed under Creative Commons Attribution 3.0:
https://creativecommons.org/licenses/by/3.0/

The source repository's LICENSE.md identifies the film and license. The excerpt
was resized and transcoded for Emuru's bounded ring-3 media demonstration.
