/**************************************************************************
    Lightspark, a free flash player implementation

    Copyright (C) 2009-2013  Alessandro Pignotti (a.pignotti@sssup.it)

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU Lesser General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU Lesser General Public License for more details.

    You should have received a copy of the GNU Lesser General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
**************************************************************************/

// Modified for FlashLite, 2026-11-03: removed runtime dependencies,
// added bounded allocations and strict EOF handling; retained zlib/LZMA filters.
#include "streams.h"
#include <cassert>
#include <cstdio>
#include <stdexcept>
#define LZMA_PROP_LENGTH 5
namespace flashlite::detail {
using namespace std;
uncompressing_filter::uncompressing_filter(streambuf *b) : backend(b), consumed(0), eof(false) {}

int uncompressing_filter::underflow() {
    assert(gptr() == egptr());
    if (eof)
        return -1;

    // First of all we add the length of the buffer to the consumed variable
    if (gptr())
        consumed += (gptr() - eback());

    int available = fillBuffer();
    setg(buffer, buffer, buffer + available);
    if (available == 0)
        return traits_type::eof();

    // Cast to unsigned, otherwise 0xff would become eof
    return (unsigned char)buffer[0];
}

streampos uncompressing_filter::seekoff(off_type off, ios_base::seekdir dir,
                                        ios_base::openmode mode) {
    if (off != 0 || dir != ios_base::cur || !(mode & ios_base::in))
        return streampos(off_type(-1));
    // The current offset is the amount of byte completely consumed plus the amount used in the
    // buffer
    std::streamoff ret = consumed + (gptr() - eback());
    return ret;
}

zlib_filter::zlib_filter(streambuf *b) : uncompressing_filter(b) {
    strm.zalloc = Z_NULL;
    strm.zfree = Z_NULL;
    strm.opaque = Z_NULL;
    strm.avail_in = 0;
    strm.next_in = Z_NULL;
    int ret = inflateInit(&strm);
    if (ret != Z_OK)
        throw std::runtime_error("Failed to initialize ZLib");
    setg(buffer, buffer, buffer);
    consumed += pubseekoff(0, ios_base::cur, ios_base::in);
}

zlib_filter::~zlib_filter() {
    inflateEnd(&strm);
}

int zlib_filter::fillBuffer() {
    strm.avail_out = sizeof(buffer);
    strm.next_out = (unsigned char *)buffer;
    do {
        if (strm.avail_in == 0) {
            int real_count = backend->sgetn(compressed_buffer, sizeof(compressed_buffer));
            if (real_count == 0) {
                // The reference inflates lazily and keeps the bytes produced
                // before a truncated deflate stream (its tag decoder then
                // degrades at the first incomplete tag), so backend
                // exhaustion without Z_STREAM_END ends the buffer instead of
                // failing the whole movie.
                eof = true;
                return sizeof(buffer) - strm.avail_out;
            }
            strm.next_in = (unsigned char *)compressed_buffer;
            strm.avail_in = real_count;
        }
        int ret = inflate(&strm, Z_NO_FLUSH);
        if (ret == Z_STREAM_END) {
            // The stream ended, close the buffer here
            eof = true;
            break;
        } else if (ret != Z_OK)
            throw std::runtime_error("Unexpected Zlib error");
    } while (strm.avail_out != 0);

    return sizeof(buffer) - strm.avail_out;
}

liblzma_filter::liblzma_filter(streambuf *b) : uncompressing_filter(b) {
    strm = LZMA_STREAM_INIT;
    setg((char *)buffer, (char *)buffer, (char *)buffer);
    consumed += pubseekoff(0, ios_base::cur, ios_base::in);

    // First 32 bit uint is the compressed file length, which we
    // ignore
    streamsize nbytes = backend->sgetn((char *)compressed_buffer, sizeof(uint32_t));
    if (nbytes != sizeof(uint32_t))
        throw std::runtime_error("Unexpected end of file");

    /* SWF uses a deprecated (pre-5.0?) LZMA SDK stream format,
     * which differs slightly from the newer liblzma's lzma_alone
     * format. The both begin with 5 byte property data. The
     * lzma_alone continues with a 64 bit int uncompressed file
     * length variable, which is missing from the older format.
     * And then both contain the compressed LZMA data, which ends
     * with a LZMA end-of-payload marker.
     *
     * To process the stream with liblzma, we append the length
     * variable here manually. A special value 0xFFFF FFFF FFFF
     * FFFF means that the uncompressed length is unknown.
     */
    assert(LZMA_PROP_LENGTH + sizeof(int64_t) < sizeof(compressed_buffer));
    nbytes = backend->sgetn((char *)compressed_buffer, LZMA_PROP_LENGTH);
    if (nbytes != LZMA_PROP_LENGTH)
        throw std::runtime_error("Unexpected end of file");
    for (unsigned int i = 0; i < sizeof(int64_t); i++)
        compressed_buffer[LZMA_PROP_LENGTH + i] = 0xFF;

    // Validate the header before allocating decoder state: a throwing
    // constructor does not run this class's destructor.
    lzma_ret ret = lzma_alone_decoder(&strm, 256ULL * 1024 * 1024);
    if (ret != LZMA_OK) {
        lzma_end(&strm);
        throw std::runtime_error("Failed to initialize lzma decoder");
    }
    strm.next_in = compressed_buffer;
    strm.avail_in = LZMA_PROP_LENGTH + sizeof(int64_t);
}

liblzma_filter::~liblzma_filter() {
    lzma_end(&strm);
}

int liblzma_filter::fillBuffer() {
    strm.avail_out = sizeof(buffer);
    strm.next_out = (uint8_t *)buffer;
    do {
        if (strm.avail_in == 0) {
            int real_count = backend->sgetn((char *)compressed_buffer, sizeof(compressed_buffer));
            if (real_count == 0) {
                // File is not big enough
                throw std::runtime_error("Unexpected end of file");
            }
            strm.next_in = compressed_buffer;
            strm.avail_in = real_count;
        }

        lzma_ret ret = lzma_code(&strm, LZMA_RUN);

        if (ret == LZMA_STREAM_END) {
            // The stream ended, close the buffer here
            eof = true;
            break;
        } else if (ret != LZMA_OK) {
            char errmsg[64];
            snprintf(errmsg, 64, "lzma decoder error %d", (int)ret);
            throw std::runtime_error(errmsg);
        }
    } while (strm.avail_out != 0);

    return sizeof(buffer) - strm.avail_out;
}

} // namespace flashlite::detail
