The Wayland clipboard bridge now syncs HTML and images in addition to plain
text. Images are converted between the peer's bitmap format and PNG using
ffmpeg or Python Pillow when available.
