package tarx

import (
	"bytes"
	"fmt"
	"sort"
	"strconv"
	"strings"
	"time"
)

// PAXRecord is one decoded PAX key/value record.
type PAXRecord struct {
	Key    string
	Value  string
	Length int
}

// EncodePAXRecord encodes one PAX record using the length-prefixed framing:
//
//	<total_len> <key>=<value>\n
//
// The length includes its own decimal digits. The digit count is solved as a
// fixed point, so a carry such as 99 -> 100 cannot make the prefix too short.
func EncodePAXRecord(key, value string) ([]byte, error) {
	if key == "" || strings.ContainsAny(key, "=\x00") {
		return nil, fmt.Errorf("%w: invalid key %q", ErrPAXRecord, key)
	}
	// Everything except the decimal length prefix: leading space, key, '=',
	// value and trailing newline.
	bodyLength := len(key) + len(value) + 3
	for digits := 1; ; digits++ {
		total := bodyLength + digits
		if len(strconv.FormatInt(int64(total), 10)) == digits {
			var record bytes.Buffer
			record.WriteString(strconv.Itoa(total))
			record.WriteByte(' ')
			record.WriteString(key)
			record.WriteByte('=')
			record.WriteString(value)
			record.WriteByte('\n')
			if record.Len() != total {
				return nil, fmt.Errorf("%w: internal length mismatch", ErrPAXRecord)
			}
			return record.Bytes(), nil
		}
		if digits > 30 {
			return nil, fmt.Errorf("%w: record is too large", ErrPAXRecord)
		}
	}
}

// EncodePAXMap encodes records in lexicographic key order. Order is not
// semantically significant, but deterministic output simplifies tests and
// reproducible archives.
func EncodePAXMap(records map[string]string) ([]byte, error) {
	keys := make([]string, 0, len(records))
	for key := range records {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	var out bytes.Buffer
	for _, key := range keys {
		record, err := EncodePAXRecord(key, records[key])
		if err != nil {
			return nil, err
		}
		out.Write(record)
	}
	return out.Bytes(), nil
}

// DecodePAX decodes all records in a PAX data block. The input must be the
// exact PAX payload declared by the USTAR size field; block padding may be
// present as trailing NUL bytes and is ignored only when it is all zero.
func DecodePAX(data []byte) (map[string]string, error) {
	records, err := DecodePAXRecords(data)
	if err != nil {
		return nil, err
	}
	result := make(map[string]string, len(records))
	for _, record := range records {
		result[record.Key] = record.Value
	}
	return result, nil
}

// DecodePAXRecords decodes PAX records while preserving their order.
func DecodePAXRecords(data []byte) ([]PAXRecord, error) {
	var records []PAXRecord
	pos := 0
	for pos < len(data) {
		if data[pos] == 0 {
			if len(bytes.TrimLeft(data[pos:], "\x00")) == 0 {
				break
			}
			return nil, fmt.Errorf("%w: unexpected NUL at byte %d", ErrPAXRecord, pos)
		}

		space := bytes.IndexByte(data[pos:], ' ')
		if space < 0 {
			return nil, fmt.Errorf("%w: missing length separator at byte %d", ErrPAXRecord, pos)
		}
		lengthText := data[pos : pos+space]
		for _, c := range lengthText {
			if c < '0' || c > '9' {
				return nil, fmt.Errorf("%w: non-decimal length %q", ErrPAXRecord, lengthText)
			}
		}
		totalLength, err := strconv.Atoi(string(lengthText))
		if err != nil || totalLength < len(lengthText)+3 {
			return nil, fmt.Errorf("%w: invalid length %q", ErrPAXRecord, lengthText)
		}
		end := pos + totalLength
		if end > len(data) {
			return nil, fmt.Errorf("%w: record exceeds PAX data at byte %d", ErrPAXRecord, pos)
		}
		record := data[pos:end]
		if record[totalLength-1] != '\n' {
			return nil, fmt.Errorf("%w: record does not end with newline", ErrPAXRecord)
		}
		bodyStart := len(lengthText) + 1
		body := record[bodyStart : totalLength-1]
		equals := bytes.IndexByte(body, '=')
		if equals <= 0 {
			return nil, fmt.Errorf("%w: missing key=value separator", ErrPAXRecord)
		}
		key := string(body[:equals])
		value := string(body[equals+1:])
		if strings.ContainsRune(key, 0) {
			return nil, fmt.Errorf("%w: NUL in key", ErrPAXRecord)
		}
		records = append(records, PAXRecord{Key: key, Value: value, Length: totalLength})
		pos = end
	}
	return records, nil
}

// FormatPAXTime formats a time as PAX decimal seconds with up to nine
// fractional digits, trimming trailing zeroes like GNU tar.
func FormatPAXTime(t time.Time) string {
	seconds := t.Unix()
	nanos := t.Nanosecond()
	if nanos == 0 {
		return strconv.FormatInt(seconds, 10)
	}
	fraction := fmt.Sprintf("%09d", nanos)
	fraction = strings.TrimRight(fraction, "0")
	return strconv.FormatInt(seconds, 10) + "." + fraction
}

// ParsePAXTime parses PAX times such as 1796496086.380869999. More than nine
// fractional digits are truncated to nanosecond precision.
func ParsePAXTime(value string) (time.Time, error) {
	sign := int64(1)
	text := value
	if strings.HasPrefix(text, "-") {
		sign = -1
		text = text[1:]
	}
	secondsText, fraction, hasFraction := strings.Cut(text, ".")
	seconds, err := strconv.ParseInt(secondsText, 10, 64)
	if err != nil {
		return time.Time{}, fmt.Errorf("%w: invalid time %q", ErrPAXRecord, value)
	}
	nanos := int64(0)
	if hasFraction {
		if fraction == "" {
			return time.Time{}, fmt.Errorf("%w: empty fractional time %q", ErrPAXRecord, value)
		}
		digits := make([]byte, 9)
		for i := range digits {
			digits[i] = '0'
		}
		for i := 0; i < len(fraction) && i < 9; i++ {
			if fraction[i] < '0' || fraction[i] > '9' {
				return time.Time{}, fmt.Errorf("%w: invalid fractional time %q", ErrPAXRecord, value)
			}
			digits[i] = fraction[i]
		}
		nanos, err = strconv.ParseInt(string(digits), 10, 64)
		if err != nil {
			return time.Time{}, fmt.Errorf("%w: invalid fractional time %q", ErrPAXRecord, value)
		}
	}
	if sign < 0 {
		return time.Unix(-seconds, -nanos).UTC(), nil
	}
	return time.Unix(seconds, nanos).UTC(), nil
}

// applyPAXRecords overlays PAX records onto a USTAR-derived Header. Known
// POSIX fields are typed; SCHILY.xattr.* records populate Xattrs. Unknown
// records are retained by the caller in Entry maps.
func applyPAXRecords(h *Header, records map[string]string) error {
	if h.Xattrs == nil {
		h.Xattrs = map[string]string{}
	}
	for key, value := range records {
		switch key {
		case "path":
			h.Name = value
		case "linkpath":
			h.LinkName = value
		case "size":
			size, err := strconv.ParseInt(value, 10, 64)
			if err != nil || size < 0 {
				return fmt.Errorf("%w: invalid size %q", ErrPAXRecord, value)
			}
			h.Size = size
		case "uid":
			uid, err := strconv.Atoi(value)
			if err != nil || uid < 0 {
				return fmt.Errorf("%w: invalid uid %q", ErrPAXRecord, value)
			}
			h.UID = uid
		case "gid":
			gid, err := strconv.Atoi(value)
			if err != nil || gid < 0 {
				return fmt.Errorf("%w: invalid gid %q", ErrPAXRecord, value)
			}
			h.GID = gid
		case "uname":
			h.UserName = value
		case "gname":
			h.GroupName = value
		case "mtime":
			t, err := ParsePAXTime(value)
			if err != nil {
				return err
			}
			h.ModTime = t
		case "atime":
			t, err := ParsePAXTime(value)
			if err != nil {
				return err
			}
			h.AccessTime = t
		case "ctime":
			t, err := ParsePAXTime(value)
			if err != nil {
				return err
			}
			h.ChangeTime = t
		default:
			if strings.HasPrefix(key, "SCHILY.xattr.") {
				h.Xattrs[strings.TrimPrefix(key, "SCHILY.xattr.")] = value
			}
		}
	}
	return nil
}

func paxRecordsForHeader(h *Header) map[string]string {
	return paxRecordsForHeaderOptions(h, true)
}

func paxRecordsForHeaderOptions(h *Header, includeSize bool) map[string]string {
	records := map[string]string{}
	for key, value := range h.PAX {
		records[key] = value
	}
	set := func(key, value string) {
		if _, exists := records[key]; !exists {
			records[key] = value
		}
	}
	if len(h.Name) > lenName {
		set("path", h.Name)
	}
	if len(h.LinkName) > lenLinkName {
		set("linkpath", h.LinkName)
	}
	if includeSize && h.Size >= int64(1)<<33 {
		set("size", strconv.FormatInt(h.Size, 10))
	}
	if h.UID > 0o7777777 {
		set("uid", strconv.Itoa(h.UID))
	}
	if h.GID > 0o7777777 {
		set("gid", strconv.Itoa(h.GID))
	}
	if len(h.UserName) > lenUname {
		set("uname", h.UserName)
	}
	if len(h.GroupName) > lenGname {
		set("gname", h.GroupName)
	}
	if !h.ModTime.IsZero() && h.ModTime.Nanosecond() != 0 {
		set("mtime", FormatPAXTime(h.ModTime))
	}
	if !h.AccessTime.IsZero() && h.AccessTime.Nanosecond() != 0 {
		set("atime", FormatPAXTime(h.AccessTime))
	}
	if !h.ChangeTime.IsZero() && h.ChangeTime.Nanosecond() != 0 {
		set("ctime", FormatPAXTime(h.ChangeTime))
	}
	for name, value := range h.Xattrs {
		set("SCHILY.xattr."+name, value)
	}
	return records
}
