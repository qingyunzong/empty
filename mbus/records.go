package mbus

// difDataLen maps the low nibble of a DIF (without continuation bit) to the
// encoded value length in bytes. Code 0x0F is a special function DIF whose
// length is carried by a following byte. Codes 7..14 are reserved.
var difDataLen = [16]int{
	0: 0, // no data
	1: 1, // 8-bit integer
	2: 2, // 16-bit integer
	3: 3, // 24-bit integer
	4: 4, // 32-bit integer / binary-coded float
	5: 4, // 32-bit real
	6: 6, // 48-bit integer
	// 7..14 reserved
	15: -1, // special function: explicit one-byte length follows
}

// ParseRecords parses the DIF/VIF data records of a long-frame payload
// (C A [user data]). It is safe to call directly on Frame.Payload.
//
// Every DIF/DIFE and VIF/VIFE continuation chain is capped at
// MaxRecordChains bytes and checked against the payload boundary, so crafted
// extension bits can never produce an unbounded loop or an out-of-range
// slice. Idle filler bytes (0x00) and the 0F 00 stop record terminate
// parsing.
func ParseRecords(payload []byte) ([]Record, error) {
	return parseRecords(payload, nil)
}

func parseRecords(payload []byte, out []Record) ([]Record, error) {
	pos := 2 // skip C and A; user data begins at offset 2
	for pos < len(payload) {
		if payload[pos] == 0x00 {
			// Idle filler / stop marker; remaining bytes are padding.
			return out, nil
		}
		if len(out) >= MaxRecords {
			return out, ErrRecordCount
		}

		rec := Record{}
		rec.difStart = pos
		rec.DIF = payload[pos]
		pos++

		// DIF extension chain: bit 7 of the DIF and every DIFE is set.
		chain := 0
		for payload[pos-1]&0x80 != 0 {
			chain++
			if chain > MaxRecordChains || pos >= len(payload) {
				return out, ErrDIFChain
			}
			pos++
		}
		rec.difLen = pos - rec.difStart

		nibble := rec.DIF & 0x0F
		dataLen := difDataLen[nibble]
		switch {
		case nibble == 0x0F && pos < len(payload) && payload[pos] == 0x00:
			// 0F 00 stop record: no explicit length byte, no value.
			dataLen = 0
		case dataLen == -1:
			// Special function DIF 0x0F: an explicit length byte follows.
			if pos >= len(payload) {
				return out, ErrDIFChain
			}
			dataLen = int(payload[pos])
			pos++
			if dataLen > len(payload)-pos {
				return out, ErrValueOverflow
			}
		case dataLen == 0 && nibble != 0:
			// Reserved DIF code 7..14.
			return out, ErrDIFChain
		}

		if pos >= len(payload) {
			return out, ErrVIFChain
		}

		// VIF chain, optionally introduced by a secondary VIF prefix.
		rec.vifStart = pos
		if payload[pos] == 0x7F {
			rec.Secondary = true
			pos++
			if pos >= len(payload) {
				return out, ErrVIFChain
			}
		}
		rec.VIF = payload[pos]
		pos++
		chain = 0
		for payload[pos-1]&0x80 != 0 {
			chain++
			if chain > MaxRecordChains || pos >= len(payload) {
				return out, ErrVIFChain
			}
			pos++
		}
		rec.vifLen = pos - rec.vifStart

		// An ASCII VIF (0x7C), primary or secondary, prefixes the value
		// with its own length byte.
		if rec.VIF == 0x7C {
			if pos >= len(payload) {
				return out, ErrVIFChain
			}
			asciiLen := int(payload[pos])
			pos++
			if asciiLen > len(payload)-pos {
				return out, ErrValueOverflow
			}
			dataLen = asciiLen
		}

		if dataLen > len(payload)-pos {
			return out, ErrValueOverflow
		}
		rec.dataStart = pos
		rec.dataLen = dataLen
		pos += dataLen

		rec.DIFExt = payload[rec.difStart+1 : rec.difStart+rec.difLen]
		rec.VIFExt = payload[rec.vifStart+1 : rec.vifStart+rec.vifLen]
		rec.Data = payload[rec.dataStart : rec.dataStart+rec.dataLen]

		// 0F 00 is the conventional "end of records" marker.
		if rec.DIF == 0x0F && rec.VIF == 0x00 && !rec.Secondary {
			out = append(out, rec)
			return out, nil
		}
		out = append(out, rec)
	}
	return out, nil
}
