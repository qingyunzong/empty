package tarx

import (
	"bytes"
	"errors"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"
)

func nextEntry(t *testing.T, reader *Reader) *Entry {
	t.Helper()
	entry, err := reader.Next()
	if err != nil {
		t.Fatalf("Reader.Next: %v", err)
	}
	return entry
}

func expectEOF(t *testing.T, reader *Reader) {
	t.Helper()
	_, err := reader.Next()
	if !errors.Is(err, io.EOF) {
		t.Fatalf("expected io.EOF, got %v", err)
	}
}

func readEntry(t *testing.T, entry *Entry) []byte {
	t.Helper()
	rc, err := entry.Open()
	if err != nil {
		t.Fatalf("Entry.Open: %v", err)
	}
	defer rc.Close()
	data, err := io.ReadAll(rc)
	if err != nil {
		t.Fatalf("ReadAll entry: %v", err)
	}
	return data
}

func readAtExact(t *testing.T, reader *SparseReader, offset int64, want []byte) {
	t.Helper()
	got := make([]byte, len(want))
	n, err := reader.ReadAt(got, offset)
	if err != nil {
		t.Fatalf("SparseReader.ReadAt(%d): %v", offset, err)
	}
	if n != len(want) || !bytes.Equal(got, want) {
		t.Fatalf("ReadAt(%d) = %q (%d bytes), want %q", offset, got, n, want)
	}
}

func TestPAXRecordFixedPointAndRoundTrip(t *testing.T) {
	for valueLength := 0; valueLength <= 140; valueLength++ {
		key := "k"
		value := strings.Repeat("x", valueLength)
		record, err := EncodePAXRecord(key, value)
		if err != nil {
			t.Fatalf("EncodePAXRecord len=%d: %v", valueLength, err)
		}
		prefix := strings.SplitN(string(record), " ", 2)[0]
		declared, err := strconv.Atoi(prefix)
		if err != nil {
			t.Fatalf("bad length prefix %q: %v", prefix, err)
		}
		if declared != len(record) {
			t.Fatalf("declared length %d != actual %d (valueLen=%d)", declared, len(record), valueLength)
		}
		records, err := DecodePAXRecords(record)
		if err != nil {
			t.Fatalf("DecodePAXRecords len=%d: %v", valueLength, err)
		}
		if len(records) != 1 || records[0].Key != key || records[0].Value != value {
			t.Fatalf("round trip mismatch at valueLen=%d: %+v", valueLength, records)
		}
	}

	value := strings.Repeat("v", 93)
	carryRecord := append([]byte("100 k="), []byte(value)...)
	carryRecord = append(carryRecord, '\n')
	if len(carryRecord) != 100 {
		t.Fatalf("carry fixture length = %d, want 100", len(carryRecord))
	}
	records, err := DecodePAXRecords(carryRecord)
	if err != nil {
		t.Fatalf("DecodePAX carry record: %v", err)
	}
	if len(records) != 1 || records[0].Value != value || records[0].Length != 100 {
		t.Fatalf("bad carry decode: %+v", records)
	}

	multibyteValue := strings.Repeat("超长虚拟磁盘镜像", 10)
	record, err := EncodePAXRecord("path", multibyteValue)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := DecodePAX(record)
	if err != nil {
		t.Fatal(err)
	}
	if decoded["path"] != multibyteValue || len(multibyteValue) <= 100 {
		t.Fatalf("multibyte PAX round trip failed: value bytes=%d", len(multibyteValue))
	}

	binaryXattr := "xattr\x00binary-value"
	binaryRecord, err := EncodePAXRecord("SCHILY.xattr.user.binary", binaryXattr)
	if err != nil {
		t.Fatal(err)
	}
	binaryDecoded, err := DecodePAX(binaryRecord)
	if err != nil {
		t.Fatal(err)
	}
	if binaryDecoded["SCHILY.xattr.user.binary"] != binaryXattr {
		t.Fatal("binary PAX value with NUL did not round trip")
	}
}

func TestUSTAROctalBase256ChecksumAndEOF(t *testing.T) {
	header := &Header{
		Name:     "测试-超大数值",
		Mode:     0o644,
		UID:      1000,
		GID:      1000,
		Size:     1 << 33,
		ModTime:  time.Unix(1700000000, 0).UTC(),
		Typeflag: TypeRegular,
		DevMajor: 0,
		DevMinor: 0,
	}
	block, err := encodeUSTARBlock(header, header.Size)
	if err != nil {
		t.Fatalf("encodeUSTARBlock: %v", err)
	}
	if block[offSize]&0x80 == 0 {
		t.Fatal("size field did not use GNU Base-256 encoding")
	}
	if modeField := block[offMode : offMode+lenMode]; modeField[0] != '0' || modeField[lenMode-1] != 0 || string(modeField[:lenMode-1]) != "0000644" {
		t.Fatalf("mode field is not ASCII octal with NUL terminator: %q", modeField)
	}
	raw, err := parseHeaderBlock(block)
	if err != nil {
		t.Fatalf("parseHeaderBlock: %v", err)
	}
	if raw.Size != 1<<33 {
		t.Fatalf("Base-256 size = %d", raw.Size)
	}

	octalHeader := *header
	octalHeader.Size = 0o77777777777
	octalBlock, err := encodeUSTARBlock(&octalHeader, octalHeader.Size)
	if err != nil {
		t.Fatal(err)
	}
	octalRaw, err := parseHeaderBlock(octalBlock)
	if err != nil {
		t.Fatal(err)
	}
	if octalRaw.Size != 0o77777777777 || octalBlock[offSize]&0x80 != 0 {
		t.Fatalf("octal boundary decode/size marker failed: %d", octalRaw.Size)
	}
	sizeField := octalBlock[offSize : offSize+lenSize]
	if sizeField[lenSize-1] != 0 || strings.TrimRight(string(sizeField[:lenSize-1]), "01234567") != "" {
		t.Fatalf("octal size field is not ASCII octal with NUL terminator: %q", sizeField)
	}

	signedBlock := append([]byte(nil), block...)
	for i := offChecksum; i < offChecksum+lenChecksum; i++ {
		signedBlock[i] = ' '
	}
	_, signedSum := checksumSums(signedBlock)
	if err := putNumber(signedBlock[offChecksum:offChecksum+lenChecksum], signedSum); err != nil {
		t.Fatal(err)
	}
	if err := verifyChecksum(signedBlock); err != nil {
		t.Fatalf("signed checksum compatibility failed: %v", err)
	}

	corrupt := append([]byte(nil), block...)
	corrupt[0] ^= 0x01
	if err := verifyChecksum(corrupt); !errors.Is(err, ErrChecksum) {
		t.Fatalf("corrupt checksum error = %v, want ErrChecksum", err)
	}

	eof := make([]byte, 2*BlockSize)
	if !isZeroBlock(eof[:BlockSize]) || !isZeroBlock(eof[BlockSize:]) {
		t.Fatal("double EOF block fixture is not zero")
	}
}

func TestLongMultibytePathPAXXattrAndNanos(t *testing.T) {
	longName := "backup/虚拟磁盘-" + strings.Repeat("镜像备份", 12) + ".bin"
	if len(longName) <= 100 {
		t.Fatalf("test path is only %d bytes", len(longName))
	}
	payload := []byte("long UTF-8 path and PAX metadata\n")
	modTime := time.Unix(1700000000, 123456789).UTC()
	accessTime := time.Unix(1700000001, 234567890).UTC()
	changeTime := time.Unix(1700000002, 345678901).UTC()

	var archive bytes.Buffer
	writer := NewWriter(&archive)
	header := Header{
		Name:       longName,
		Mode:       0o644,
		UID:        1000,
		GID:        1000,
		Size:       int64(len(payload)),
		ModTime:    modTime,
		AccessTime: accessTime,
		ChangeTime: changeTime,
		Typeflag:   TypeRegular,
		Xattrs: map[string]string{
			"user.test-xattr": "扩展属性-值",
		},
	}
	if err := writer.WriteEntry(header, bytes.NewReader(payload)); err != nil {
		t.Fatalf("WriteEntry: %v", err)
	}
	if err := writer.Close(); err != nil {
		t.Fatalf("Close: %v", err)
	}
	if archive.Len()%BlockSize != 0 {
		t.Fatalf("archive length %d is not block aligned", archive.Len())
	}
	tail := archive.Bytes()[archive.Len()-2*BlockSize:]
	if !isZeroBlock(tail[:BlockSize]) || !isZeroBlock(tail[BlockSize:]) {
		t.Fatal("archive does not end with two zero blocks")
	}

	reader := NewReader(bytes.NewReader(archive.Bytes()))
	entry := nextEntry(t, reader)
	if entry.Header.Name != longName {
		t.Fatalf("name = %q (%d bytes), want %q (%d bytes)", entry.Header.Name, len(entry.Header.Name), longName, len(longName))
	}
	if entry.LocalPAX["path"] != longName {
		t.Fatalf("LocalPAX path = %q", entry.LocalPAX["path"])
	}
	if !entry.Header.ModTime.Equal(modTime) || entry.Header.ModTime.Nanosecond() != 123456789 {
		t.Fatalf("mtime = %v", entry.Header.ModTime)
	}
	if !entry.Header.AccessTime.Equal(accessTime) || entry.Header.AccessTime.Nanosecond() != 234567890 {
		t.Fatalf("atime = %v", entry.Header.AccessTime)
	}
	if !entry.Header.ChangeTime.Equal(changeTime) || entry.Header.ChangeTime.Nanosecond() != 345678901 {
		t.Fatalf("ctime = %v", entry.Header.ChangeTime)
	}
	if entry.Header.Xattrs["user.test-xattr"] != "扩展属性-值" {
		t.Fatalf("xattr = %#v", entry.Header.Xattrs)
	}
	if got := readEntry(t, entry); !bytes.Equal(got, payload) {
		t.Fatalf("payload = %q, want %q", got, payload)
	}
	expectEOF(t, reader)
}

func TestGlobalLocalPAXInheritanceAndOverride(t *testing.T) {
	globalTime := time.Unix(1700000000, 123456789).UTC()
	var archive bytes.Buffer
	writer := NewWriter(&archive)
	if err := writer.WriteGlobalPAX(map[string]string{
		"uid":           "2000",
		"gid":           "2001",
		"mtime":         FormatPAXTime(globalTime),
		"custom.global": "global-value",
	}); err != nil {
		t.Fatal(err)
	}
	if err := writer.WriteEntry(Header{Name: "a.txt", Mode: 0o644, UID: 1000, GID: 1000, Size: 1}, strings.NewReader("a")); err != nil {
		t.Fatal(err)
	}
	if err := writer.WriteEntry(Header{
		Name: "b.txt",
		Mode: 0o644,
		UID:  1000,
		GID:  1000,
		Size: 1,
		PAX:  map[string]string{"uid": "3000", "custom.local": "local-value"},
	}, strings.NewReader("b")); err != nil {
		t.Fatal(err)
	}
	if err := writer.WriteEntry(Header{Name: "c.txt", Mode: 0o644, UID: 1000, GID: 1000, Size: 1}, strings.NewReader("c")); err != nil {
		t.Fatal(err)
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}

	reader := NewReader(bytes.NewReader(archive.Bytes()))
	first := nextEntry(t, reader)
	if first.Header.UID != 2000 || first.Header.GID != 2001 {
		t.Fatalf("global UID/GID = %d/%d, want 2000/2001", first.Header.UID, first.Header.GID)
	}
	if !first.Header.ModTime.Equal(globalTime) {
		t.Fatalf("global mtime = %v, want %v", first.Header.ModTime, globalTime)
	}
	if first.GlobalPAX["custom.global"] != "global-value" {
		t.Fatalf("global custom record missing: %#v", first.GlobalPAX)
	}
	if got := readEntry(t, first); string(got) != "a" {
		t.Fatalf("first payload = %q", got)
	}

	second := nextEntry(t, reader)
	if second.Header.UID != 3000 {
		t.Fatalf("local uid override = %d, want 3000", second.Header.UID)
	}
	if second.Header.GID != 2001 {
		t.Fatalf("local entry inherited gid = %d, want global 2001", second.Header.GID)
	}
	if second.LocalPAX["custom.local"] != "local-value" || second.LocalPAX["uid"] != "3000" {
		t.Fatalf("local PAX not decoded: %#v", second.LocalPAX)
	}
	if second.GlobalPAX["uid"] != "2000" {
		t.Fatalf("global map lost uid: %#v", second.GlobalPAX)
	}
	if got := readEntry(t, second); string(got) != "b" {
		t.Fatalf("second payload = %q", got)
	}

	third := nextEntry(t, reader)
	if third.Header.UID != 2000 {
		t.Fatalf("local override leaked to next entry: UID=%d", third.Header.UID)
	}
	if third.Header.GID != 2001 {
		t.Fatalf("third GID = %d, want inherited 2001", third.Header.GID)
	}
	if _, exists := third.LocalPAX["custom.local"]; exists {
		t.Fatal("local PAX records leaked to following entry")
	}
	if got := readEntry(t, third); string(got) != "c" {
		t.Fatalf("third payload = %q", got)
	}
	expectEOF(t, reader)
}

func TestPAXLongLinkPathAndLargeSizeRecord(t *testing.T) {
	longLink := "targets/" + strings.Repeat("超长符号链接目标", 20) + ".target"
	if len(longLink) <= 100 {
		t.Fatalf("link target bytes=%d", len(longLink))
	}

	records := paxRecordsForHeader(&Header{
		Name:     "link.img",
		LinkName: longLink,
		Size:     1 << 33,
		Typeflag: TypeSymlink,
	})
	if records["linkpath"] != longLink {
		t.Fatalf("missing long linkpath PAX record: %q", records["linkpath"])
	}
	if records["size"] != strconv.FormatInt(1<<33, 10) {
		t.Fatalf("large size PAX record = %q", records["size"])
	}
	encoded, err := EncodePAXMap(records)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := DecodePAX(encoded)
	if err != nil {
		t.Fatal(err)
	}
	if decoded["linkpath"] != longLink || decoded["size"] != strconv.FormatInt(1<<33, 10) {
		t.Fatalf("PAX map round trip failed: %#v", decoded)
	}

	var archive bytes.Buffer
	writer := NewWriter(&archive)
	header := Header{
		Name:     "long-link",
		LinkName: longLink,
		Mode:     0o777,
		Typeflag: TypeSymlink,
	}
	if err := writer.WriteEntry(header, nil); err != nil {
		t.Fatalf("WriteEntry symlink: %v", err)
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}
	reader := NewReader(bytes.NewReader(archive.Bytes()))
	entry := nextEntry(t, reader)
	if entry.Header.Typeflag != TypeSymlink || entry.Header.LinkName != longLink {
		t.Fatalf("symlink decoded type=%v link=%q", entry.Header.Typeflag, entry.Header.LinkName)
	}
	expectEOF(t, reader)
}

func TestSafeJoinAndPathTraversalExtraction(t *testing.T) {
	valid, err := SafeJoin(t.TempDir(), "backup/image.img")
	if err != nil {
		t.Fatalf("SafeJoin valid: %v", err)
	}
	if filepath.Base(valid) != "image.img" {
		t.Fatalf("unexpected target %s", valid)
	}

	unsafeNames := []string{
		"../../../etc/passwd",
		"/etc/passwd",
		"foo/../../bar",
		"../outside/image.img",
		"backup/../../escape",
	}
	for _, name := range unsafeNames {
		if _, err := CleanArchivePath(name); !errors.Is(err, ErrPathTraversal) {
			t.Fatalf("CleanArchivePath(%q) error = %v, want ErrPathTraversal", name, err)
		}
	}

	var archive bytes.Buffer
	writer := NewWriter(&archive)
	for _, name := range unsafeNames {
		payload := []byte("x")
		if err := writer.WriteEntry(Header{Name: name, Mode: 0o644, Size: int64(len(payload)), Typeflag: TypeRegular}, bytes.NewReader(payload)); err != nil {
			t.Fatalf("write %q: %v", name, err)
		}
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}
	root := t.TempDir()
	err = ExtractArchive(bytes.NewReader(archive.Bytes()), root)
	if !errors.Is(err, ErrPathTraversal) {
		t.Fatalf("ExtractArchive error = %v, want ErrPathTraversal", err)
	}
	entries, _ := os.ReadDir(root)
	if len(entries) != 0 {
		t.Fatalf("extraction created files under unsafe root: %v", entries)
	}
}

func TestSparseMapValidationRejectsBadIntervals(t *testing.T) {
	cases := []struct {
		name     string
		realSize int64
		pairs    []Segment
	}{
		{"offset beyond size", 16, []Segment{{Offset: 20, Length: 1}}},
		{"end beyond size", 16, []Segment{{Offset: 8, Length: 10}}},
		{"overlap", 100, []Segment{{Offset: 0, Length: 10}, {Offset: 5, Length: 10}}},
		{"unsorted", 100, []Segment{{Offset: 10, Length: 5}, {Offset: 0, Length: 5}}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if _, err := BuildSparseLayout(tc.realSize, tc.pairs); !errors.Is(err, ErrSparseLayout) {
				t.Fatalf("BuildSparseLayout error = %v, want ErrSparseLayout", err)
			}
		})
	}

	badMap := []byte("2\n0\n10\n5\n10\n")
	block := make([]byte, BlockSize)
	copy(block, badMap)
	if _, _, err := readSparseMapBlocks(bytes.NewReader(block), BlockSize+20, 100); !errors.Is(err, ErrSparseLayout) {
		t.Fatalf("readSparseMapBlocks overlap error = %v", err)
	}
}

func TestRegularExtractAndBlockScan(t *testing.T) {
	root := t.TempDir()
	sourcePath := filepath.Join(root, "source-中文.txt")
	payload := []byte("regular extraction payload\n")
	if err := os.WriteFile(sourcePath, payload, 0o640); err != nil {
		t.Fatal(err)
	}

	var archive bytes.Buffer
	writer := NewWriter(&archive)
	if err := writer.WriteRegularPath(sourcePath, "dir/恢复文件.txt"); err != nil {
		t.Fatalf("WriteRegularPath: %v", err)
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}

	outRoot := filepath.Join(root, "out")
	genericReader := struct{ io.Reader }{bytes.NewReader(archive.Bytes())}
	if err := ExtractArchive(genericReader, outRoot); err != nil {
		t.Fatalf("ExtractArchive regular: %v", err)
	}
	restoredPath := filepath.Join(outRoot, "dir", "恢复文件.txt")
	restored, err := os.ReadFile(restoredPath)
	if err != nil {
		t.Fatalf("read restored regular file: %v", err)
	}
	if !bytes.Equal(restored, payload) {
		t.Fatalf("restored payload = %q", restored)
	}
	info, err := os.Stat(restoredPath)
	if err != nil {
		t.Fatal(err)
	}
	if info.Mode().Perm() != 0o640 {
		t.Fatalf("restored mode = %o, want 0640", info.Mode().Perm())
	}

	image := make([]byte, 10000)
	copy(image[100:105], []byte("MARK1"))
	copy(image[5000:5005], []byte("MARK2"))
	segments, err := ScanBlockSegments(bytes.NewReader(image), int64(len(image)), 512)
	if err != nil {
		t.Fatalf("ScanBlockSegments: %v", err)
	}
	want := []Segment{{Offset: 0, Length: 512}, {Offset: 4608, Length: 512}}
	if len(segments) != len(want) {
		t.Fatalf("segments = %+v, want %+v", segments, want)
	}
	for i := range want {
		if segments[i] != want[i] {
			t.Fatalf("segment %d = %+v, want %+v (all=%+v)", i, segments[i], want[i], segments)
		}
	}
}

func TestSparseSmallRandomAndStreamRestore(t *testing.T) {
	const size = int64(1 << 20)
	image := make([]byte, size)
	early := []byte("EARLY-MARK")
	middle := []byte("MIDDLE-MARK")
	tail := []byte("TAIL-MARKER-1234")
	markers := []struct {
		offset  int64
		payload []byte
	}{
		{100, early},
		{4096, middle},
		{size - 16, tail},
	}
	segments := make([]Segment, 0, len(markers))
	for _, marker := range markers {
		copy(image[marker.offset:], marker.payload)
		segments = append(segments, Segment{Offset: marker.offset, Length: int64(len(marker.payload))})
	}

	var archive bytes.Buffer
	writer := NewWriter(&archive)
	header := Header{
		Name:     "small-sparse.img",
		Mode:     0o644,
		Size:     size,
		Typeflag: TypeRegular,
		Sparse:   &SparseInfo{Major: 1, Minor: 0, RealSize: size, Segments: segments},
	}
	if err := writer.WriteSparseEntry(header, bytes.NewReader(image)); err != nil {
		t.Fatalf("WriteSparseEntry: %v", err)
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}

	reader := NewReader(bytes.NewReader(archive.Bytes()))
	entry := nextEntry(t, reader)
	if entry.Sparse == nil || entry.Header.Size != size {
		t.Fatalf("sparse entry not decoded: %+v", entry.Header)
	}
	if len(entry.Sparse.Segments) != len(segments) {
		t.Fatalf("segments = %+v", entry.Sparse.Segments)
	}
	random, err := entry.SparseReaderAt()
	if err != nil {
		t.Fatalf("SparseReaderAt: %v", err)
	}
	zeros := make([]byte, 100)
	readAtExact(t, random, 0, zeros)
	earlyWithZeroTail := make([]byte, 16)
	copy(earlyWithZeroTail, early)
	readAtExact(t, random, 100, earlyWithZeroTail)
	readAtExact(t, random, 4096, middle)
	readAtExact(t, random, size-16, tail)
	if _, err := random.Seek(100, io.SeekStart); err != nil {
		t.Fatal(err)
	}
	seeked := make([]byte, len(early))
	if _, err := io.ReadFull(random, seeked); err != nil {
		t.Fatalf("seeked sparse read: %v", err)
	}
	if !bytes.Equal(seeked, early) {
		t.Fatalf("seeked = %q", seeked)
	}

	streamed := readEntry(t, entry)
	if !bytes.Equal(streamed, image) {
		t.Fatal("streaming zero-filled sparse reconstruction differs")
	}
	expectEOF(t, reader)
}

func TestSparseOver8GiBPackRestoreAndRandomRead(t *testing.T) {
	if testing.Short() {
		t.Skip("large sparse integration test")
	}
	root := t.TempDir()
	imagePath := filepath.Join(root, "disk-虚拟磁盘-超大镜像路径-测试.bin")
	imageFile, err := os.OpenFile(imagePath, os.O_CREATE|os.O_RDWR, 0o644)
	if err != nil {
		t.Fatal(err)
	}
	const realSize = int64(9 << 30)
	if err := imageFile.Truncate(realSize); err != nil {
		t.Fatalf("truncate 9 GiB sparse image: %v", err)
	}
	markers := []struct {
		offset  int64
		payload []byte
	}{
		{100, []byte("EARLY-MARKER-123")},
		{8<<30 + 123, []byte("BIG-8G-MARKER-")},
		{realSize - 200, []byte("TAIL-MARKER-4096!!")},
	}
	for _, marker := range markers {
		if _, err := imageFile.WriteAt(marker.payload, marker.offset); err != nil {
			t.Fatalf("write marker at %d: %v", marker.offset, err)
		}
	}
	if err := imageFile.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := imageFile.Close(); err != nil {
		t.Fatal(err)
	}

	archiveName := "backup/虚拟磁盘-" + strings.Repeat("超大镜像", 10) + ".img"
	if len(archiveName) <= 100 {
		t.Fatalf("archive name bytes=%d", len(archiveName))
	}
	var archive bytes.Buffer
	writer := NewWriter(&archive)
	if err := writer.WriteSparsePath(imagePath, archiveName); err != nil {
		t.Fatalf("WriteSparsePath: %v", err)
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}
	t.Logf("9 GiB logical image archived to %d bytes", archive.Len())
	if archive.Len() > 2<<20 {
		t.Fatalf("sparse archive too large: %d bytes", archive.Len())
	}

	reader := NewReader(bytes.NewReader(archive.Bytes()))
	entry := nextEntry(t, reader)
	if entry.Header.Name != archiveName {
		t.Fatalf("decoded name length=%d want length=%d", len(entry.Header.Name), len(archiveName))
	}
	if entry.Header.Size != realSize || entry.Sparse == nil || entry.Sparse.RealSize != realSize {
		t.Fatalf("sparse size mismatch: header=%d layout=%+v", entry.Header.Size, entry.Sparse)
	}
	if err := ValidateSparseSegments(realSize, entry.Sparse.Segments); err != nil {
		t.Fatalf("decoded segments invalid: %v", err)
	}
	foundHighSegment := false
	for _, segment := range entry.Sparse.Segments {
		if segment.Offset >= 8<<30 {
			foundHighSegment = true
		}
	}
	if !foundHighSegment {
		t.Fatalf("no segment at/above 8 GiB: %+v", entry.Sparse.Segments)
	}
	random, err := entry.SparseReaderAt()
	if err != nil {
		t.Fatal(err)
	}
	for _, marker := range markers {
		readAtExact(t, random, marker.offset, marker.payload)
	}
	zeroProbe := make([]byte, 64)
	readAtExact(t, random, 0, zeroProbe)
	expectEOF(t, reader)

	restoreRoot := filepath.Join(root, "restored")
	if err := ExtractArchive(bytes.NewReader(archive.Bytes()), restoreRoot); err != nil {
		t.Fatalf("ExtractArchive sparse: %v", err)
	}
	restoredPath := filepath.Join(restoreRoot, filepath.FromSlash(archiveName))
	info, err := os.Stat(restoredPath)
	if err != nil {
		t.Fatalf("stat restored image: %v", err)
	}
	if info.Size() != realSize {
		t.Fatalf("restored size = %d, want %d", info.Size(), realSize)
	}
	stat, ok := info.Sys().(*syscall.Stat_t)
	if !ok {
		t.Fatalf("cannot inspect blocks: %T", info.Sys())
	}
	t.Logf("restored blocks=%d (512-byte units)", stat.Blocks)
	if stat.Blocks > 256 {
		t.Fatalf("restored image is not sparse enough: blocks=%d", stat.Blocks)
	}
	restoredFile, err := os.Open(restoredPath)
	if err != nil {
		t.Fatal(err)
	}
	defer restoredFile.Close()
	for _, marker := range markers {
		got := make([]byte, len(marker.payload))
		if _, err := restoredFile.ReadAt(got, marker.offset); err != nil {
			t.Fatalf("read restored marker at %d: %v", marker.offset, err)
		}
		if !bytes.Equal(got, marker.payload) {
			t.Fatalf("restored marker at %d = %q", marker.offset, got)
		}
	}
}
