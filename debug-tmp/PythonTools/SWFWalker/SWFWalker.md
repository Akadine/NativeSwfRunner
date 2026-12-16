# SWF Tag Walker

`swf_tag_walker.py` prints a recursive listing of the tags in an SWF file, including the complete hexadecimal payload of every tag. It is intended for inspecting SWF structure and comparing tag bytes during debugging.

## Requirements

- Python 3
- No third-party packages; the script uses only Python's standard library.

## Usage

From this directory:

```sh
python3 swf_tag_walker.py path/to/movie.swf
```

You can also invoke it from another directory by giving the script's path:

```sh
python3 /path/to/SWFWalker/swf_tag_walker.py path/to/movie.swf
```

The input path is the only argument. `-h` or `--help` displays the command-line help. The listing is written to standard output; file and parsing errors are written to standard error, and return a nonzero exit status.

## Supported files

The walker accepts SWF files with these signatures:

- `FWS`: uncompressed
- `CWS`: zlib-compressed
- `ZWS`: LZMA-compressed (SWF version 13 or newer)

It checks that the expanded body length matches the file size declared in the SWF header. The SWF version, compression method, file size, SHA-256 hash, stage rectangle, stage size in pixels, frame rate, and declared frame count are printed before the tag listing.

## Reading the listing

Each tag line reports:

- `scope`: `root` for the main timeline, or `sprite:<id>` for a `DefineSprite` timeline.
- `swfOffset`: byte offset of the tag header from the start of the SWF file.
- `code` and `name`: numeric tag code and its known name (`Unknown` for codes absent from the script's name table).
- `headerBytes`: tag-header size, including the optional four-byte long length.
- `length`: payload size in bytes.
- `payloadSwfOffset`: byte offset of the payload from the start of the SWF file.

Following each tag line, `payload+...` lines show the complete tag payload as hexadecimal bytes, in chunks of up to 32 bytes. The offsets on these payload lines are relative to the start of that tag's payload. The payload is shown as stored in the expanded SWF body; it is not decoded into tag-specific fields.

For `DefineSprite` (tag 39), the walker prints the sprite ID and declared frame count, then recursively lists its nested tags. The nested `End` tag is included in that sprite's listing. `ShowFrame` tags are counted to report the observed frame count.

The final `SUMMARY` reports the number of root-level tags, root-level `ShowFrame` tags, and the file's declared frame count. Sprite tags are not included in the root tag count.

## Malformed data and warnings

Invalid headers, unsupported compression, decompression failures, and truncated SWF bodies that do not match the declared size produce an error and a nonzero exit status. When a tag stream itself is malformed or ends unexpectedly, the walker prints a `TRUNCATED` message or a `WARNING` (for example, a missing `End` tag or a sprite frame-count mismatch) and stops walking the affected stream. Such tag-stream warnings are diagnostic output and do not by themselves change the successful exit status.

## Scope and limitations

This is a structural byte dumper, not a full SWF validator or decompiler. It decodes the SWF header and tag framing, recognizes `DefineSprite` nesting, and prints raw payload bytes; it does not interpret the internal contents of other tag types. Its output can be large because every payload is included.
