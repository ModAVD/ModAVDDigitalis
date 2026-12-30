// SPDX-License-Identifier: Apache-2.0
// zlib as a filter from standard input to standard output. The checksums of the
// plain text go to standard error.
//   zlib_filter 1..9    compress at this level, in small pieces
//   zlib_filter d       decompress
// Exit 3 and no more output for damaged input, 4 for anything unexpected.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static unsigned char in[5000], out[3000];

int main(int argc, char** argv) {
  if (argc != 2 || strlen(argv[1]) != 1) return 4;
  const int decompress = argv[1][0] == 'd', level = argv[1][0] - '0';
  z_stream stream;
  memset(&stream, 0, sizeof(stream));
  if (!decompress && (level < 1 || level > 9)) return 4;
  if ((decompress ? inflateInit(&stream) : deflateInit(&stream, level)) != Z_OK) return 4;
  uLong crc = crc32(0, NULL, 0), adler = adler32(0, NULL, 0);
  int result = Z_OK, last = 0;
  while (result != Z_STREAM_END) {
    if (stream.avail_in == 0 && !last) {
      stream.next_in = in;
      stream.avail_in = (uInt)fread(in, 1, sizeof(in), stdin);
      if (ferror(stdin)) return 4;
      last = feof(stdin);
      if (!decompress) {
        crc = crc32(crc, in, stream.avail_in);
        adler = adler32(adler, in, stream.avail_in);
      }
    }
    stream.next_out = out;
    stream.avail_out = sizeof(out);
    result = decompress ? inflate(&stream, Z_NO_FLUSH) : deflate(&stream, last ? Z_FINISH : Z_NO_FLUSH);
    const size_t made = sizeof(out) - stream.avail_out;
    if (result == Z_DATA_ERROR || result == Z_BUF_ERROR) return 3;
    if (result != Z_OK && result != Z_STREAM_END) return 4;
    if (decompress) {
      crc = crc32(crc, out, (uInt)made);
      adler = adler32(adler, out, (uInt)made);
    }
    if (fwrite(out, 1, made, stdout) != made) return 4;
  }
  if ((decompress ? inflateEnd(&stream) : deflateEnd(&stream)) != Z_OK || fflush(stdout) != 0) return 4;
  fprintf(stderr, "crc32=%08lx adler32=%08lx in=%lu out=%lu\n", crc, adler, stream.total_in, stream.total_out);
  return 0;
}