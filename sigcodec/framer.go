package sigcodec

import "bytes"

// locateFrame finds the end of the first complete frame in data. A zero end
// with nil error means more bytes are required. The returned protocol is the
// detected grammar when ProtocolAuto was supplied.
func locateFrame(data []byte, forced Protocol, maxMessageSize int, eof bool) (int, Protocol, error) {
	protocol := forced
	if protocol == ProtocolAuto {
		protocol = detectProtocol(data)
	}

	switch protocol {
	case ProtocolMGCP:
		end, err := locateMGCP(data, maxMessageSize, eof)
		return end, ProtocolMGCP, err
	case ProtocolMegaco:
		end, _, err := braceScan(data, maxMessageSize, eof)
		if err != nil {
			return 0, ProtocolMegaco, err
		}
		return end, ProtocolMegaco, nil
	default:
		if eof && len(data) > 0 {
			return len(data), ProtocolAuto, nil
		}
		if _, end, found := lineEnd(data, 0); found {
			return end, ProtocolAuto, nil
		}
		return 0, ProtocolAuto, nil
	}
}

// locateMGCP uses the RFC 3435 line structure.
//
// A start line is followed by colon parameters. An empty line introduces the
// optional SDP body. Because MGCP itself is datagram-oriented and has no TCP
// length prefix, a following transaction start or the RFC 3435 piggyback "."
// line is the reliable stream boundary. At EOF the buffered final message is
// handed to the strict parser.
func locateMGCP(data []byte, maxMessageSize int, eof bool) (int, error) {
	_, firstEnd, firstFound := lineEnd(data, 0)
	if !firstFound {
		if len(data) > maxMessageSize {
			return 0, tooLargeError(ProtocolMGCP, len(data))
		}
		if eof && len(data) > 0 {
			return len(data), nil
		}
		return 0, nil
	}
	if firstEnd > maxMessageSize {
		return 0, tooLargeError(ProtocolMGCP, firstEnd)
	}

	cursor := firstEnd
	bodyMode := false
	for cursor < len(data) {
		lineStart := cursor
		contentEnd, lineEndOffset, found := lineEnd(data, cursor)
		if !found {
			if len(data) > maxMessageSize {
				return 0, tooLargeError(ProtocolMGCP, len(data))
			}
			if eof {
				return len(data), nil
			}
			return 0, nil
		}

		line := data[lineStart:contentEnd]
		if lineEndOffset > maxMessageSize {
			return 0, tooLargeError(ProtocolMGCP, lineEndOffset)
		}

		if !bodyMode {
			if len(line) == 0 {
				bodyMode = true
				cursor = lineEndOffset
				continue
			}
			if bytes.Equal(line, dotSeparator) {
				return lineStart, nil
			}
			if isProtocolStartLine(line) != ProtocolAuto {
				return lineStart, nil
			}
			if bytes.IndexByte(line, ':') < 0 {
				// Let ParseMGCP report the exact missing-colon diagnostic and
				// consume the completed physical line.
				return lineEndOffset, nil
			}
		} else if bytes.Equal(line, dotSeparator) || isProtocolStartLine(line) != ProtocolAuto {
			return lineStart, nil
		}

		cursor = lineEndOffset
	}

	if len(data) > maxMessageSize {
		return 0, tooLargeError(ProtocolMGCP, len(data))
	}
	if eof {
		return len(data), nil
	}
	return 0, nil
}

func tooLargeError(protocol Protocol, offset int) error {
	return decodeError(
		ErrMessageTooLarge, protocol, 0, offset,
		"accumulated frame exceeds configured maximum",
	)
}

// hasStandaloneDotLine reports whether the pending buffer starts with the
// MGCP piggyback separator line.
func hasStandaloneDotLine(data []byte) (int, bool) {
	contentEnd, end, found := lineEnd(data, 0)
	if !found {
		return 0, false
	}
	return end, bytes.Equal(data[:contentEnd], dotSeparator)
}
