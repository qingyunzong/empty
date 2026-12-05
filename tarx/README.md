# tarx

`tarx` is a pure-Go standard-library implementation of POSIX USTAR/PAX tar
and PAX Sparse 1.0 streaming codecs for image-backup services. It does not
import or wrap `archive/tar`.

## Features

- Strict 512-byte block framing and two-zero-block EOF recognition.
- USTAR octal fields and GNU Base-256 large numeric fields.
- Unsigned and signed tar checksum acceptance.
- PAX records with exact length-prefix fixed-point encoding, including decimal
  digit carry boundaries.
- Long UTF-8 `path` and `linkpath`, `size`, `uid`, `gid`, nanosecond
  `mtime`/`atime`/`ctime`, and `SCHILY.xattr.*`.
- Global `g` PAX inheritance with per-entry `x` override and no local-record
  leakage to later entries.
- GNU PAX Sparse 1.0 maps (`GNU.sparse.major=1`, `minor=0`,
  `GNU.sparse.name`, `GNU.sparse.realsize`) with the map block preceding
  stored extents.
- Block/`SEEK_DATA` hole scanning, sequential zero-fill reconstruction, and
  `io.ReaderAt` random reads.
- Validation of out-of-bounds, unsorted and overlapping sparse intervals.
- Extraction-path rejection for absolute paths and `..` traversal.

## Pack a sparse disk image

```go
import "prescreen.local/ps-cfcebbcf8f/tarx"

var out bytes.Buffer
w := tarx.NewWriter(&out)
if err := w.WriteGlobalPAX(map[string]string{
    "backup.service": "image-backup",
}); err != nil {
    panic(err)
}
if err := w.WriteSparsePath("/var/lib/images/disk.img", "disks/disk-中文.img"); err != nil {
    panic(err)
}
if err := w.Close(); err != nil {
    panic(err)
}
```

For an in-memory `io.ReaderAt` and explicit segments, use
`Writer.WriteSparseEntry` with `Header.Sparse.Segments`. If segments are nil,
the source is scanned in 4 KiB blocks. `WriteSparsePath` uses Linux
`SEEK_DATA`/`SEEK_HOLE` when available and falls back to block scanning.

## Read and randomly access a sparse entry

```go
r := tarx.NewReader(bytes.NewReader(archiveBytes))
for {
    e, err := r.Next()
    if errors.Is(err, io.EOF) {
        break
    }
    if err != nil {
        panic(err)
    }
    if e.Sparse != nil {
        sr, err := e.SparseReaderAt()
        if err != nil {
            panic(err)
        }
        marker := make([]byte, 16)
        if _, err := sr.ReadAt(marker, 8<<30); err != nil {
            panic(err)
        }
    }
}
```

`Entry.Open` returns a sequential reconstructed logical stream with zero holes
filled. `ExtractArchive` and `Entry.ExtractTo` write sparse files segment by
segment so restored images remain sparse where the filesystem supports it.

## CLI

```sh
go run ./cmd/tarx pack -o disk.tar -name disks/disk.img disk.img
go run ./cmd/tarx list disk.tar
go run ./cmd/tarx extract -o ./restore disk.tar
```

## Verification

```sh
go test ./... -count=1
go vet ./...
```

The test suite includes a 9 GiB logical sparse image with markers above 8 GiB,
a >100-byte multibyte UTF-8 path, global/local PAX precedence, sparse map
validation, path-traversal rejection, and GNU tar/Python-compatible layout
checks performed during development.
