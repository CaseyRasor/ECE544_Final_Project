#pragma once
// HTTP server on port 80 (task pinned to core 1, where the CNN runs):
//   GET  /, /assets/*   the uploader's web page from LittleFS
//   GET  /api/status    same shape as the uploader's, so the page works as is
//   POST /api/image?depth=16|24&animal=0..3   one 320x320 raw image (multipart
//        field "image"); downscaled, classified, and answered with JSON
void web_start();
