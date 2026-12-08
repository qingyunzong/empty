package bgp

import (
	"testing"
)

func minimalMPReachValue(afi uint16, safi uint8, nextHop []byte, nlri []byte) []byte {
	value := []byte{byte(afi >> 8), byte(afi), safi, byte(len(nextHop))}
	value = append(value, nextHop...)
	value = append(value, 0) // Reserved
	return append(value, nlri...)
}

func minimalMPUnreachValue(afi uint16, safi uint8, withdrawn []byte) []byte {
	value := []byte{byte(afi >> 8), byte(afi), safi, 0, byte(len(withdrawn))}
	return append(value, withdrawn...)
}

func TestRFC7606ExtendedLengthContradictions(t *testing.T) {
	t.Run("extended length header truncated", func(t *testing.T) {
		block := []byte{AttrFlagExtendedLength, AttrOrigin, 0x01}
		message, err := DecodeMessage(rawUpdate(nil, block, nil))
		requireBGPError(t, err, ActionTreatAsWithdraw, ErrorCodeUpdate,
			UpdateSubcodeMalformedAttributeList, AttrOrigin)
		if message == nil || message.Update == nil {
			t.Fatal("partial UPDATE should be returned for treat-as-withdraw")
		}
	})

	t.Run("extended declared length overruns block", func(t *testing.T) {
		block := []byte{0xf0, AttrASPath, 0x01, 0x00, 0x02, 0x01, 0x00}
		_, err := DecodeMessage(rawUpdate(nil, block, nil))
		requireBGPError(t, err, ActionTreatAsWithdraw, ErrorCodeUpdate,
			UpdateSubcodeMalformedAttributeList, AttrASPath)
	})

	t.Run("short declared length overruns value", func(t *testing.T) {
		block := []byte{AttrFlagTransitive, AttrOrigin, 0x05, 0x00, 0x01}
		_, err := DecodeMessage(rawUpdate(nil, block, nil))
		requireBGPError(t, err, ActionTreatAsWithdraw, ErrorCodeUpdate,
			UpdateSubcodeMalformedAttributeList, AttrOrigin)
	})
}

func TestRFC7606DuplicateAttributes(t *testing.T) {
	t.Run("ordinary duplicate later occurrences discarded", func(t *testing.T) {
		first := tlv(AttrFlagTransitive, AttrOrigin, []byte{0})
		second := tlv(AttrFlagTransitive, AttrOrigin, []byte{2})
		message, err := DecodeMessage(rawUpdate(nil, append(first, second...), nil))
		if err != nil {
			t.Fatalf("ordinary duplicate should be tolerated: %v", err)
		}
		update := message.Update
		if update.Origin != 0 || !update.HasOrigin {
			t.Fatalf("first ORIGIN must win, got origin=%d has=%v", update.Origin, update.HasOrigin)
		}
		if len(update.Attributes) != 2 || len(update.DuplicateTypes) != 1 ||
			update.DuplicateTypes[0] != AttrOrigin || len(update.DiscardedDuplicates) != 1 {
			t.Fatalf("duplicate bookkeeping wrong: attrs=%d types=%v discarded=%d",
				len(update.Attributes), update.DuplicateTypes, len(update.DiscardedDuplicates))
		}
	})

	t.Run("duplicate MP_REACH resets", func(t *testing.T) {
		value := minimalMPReachValue(AFIIPv4, SAFIUnicast, []byte{1, 2, 3, 4}, nil)
		attribute := tlv(AttrFlagOptional|AttrFlagTransitive, AttrMPReachNLRI, value)
		message, err := DecodeMessage(rawUpdate(nil, append(append([]byte{}, attribute...), attribute...), nil))
		requireBGPError(t, err, ActionSessionReset, ErrorCodeUpdate,
			UpdateSubcodeMalformedAttributeList, AttrMPReachNLRI)
		if message == nil || message.Update == nil {
			t.Fatal("partial message expected with classified reset")
		}
	})

	t.Run("duplicate MP_UNREACH resets", func(t *testing.T) {
		value := minimalMPUnreachValue(AFIIPv4, SAFIUnicast, nil)
		attribute := tlv(AttrFlagOptional|AttrFlagTransitive, AttrMPUnreachNLRI, value)
		_, err := DecodeMessage(rawUpdate(nil, append(append([]byte{}, attribute...), attribute...), nil))
		requireBGPError(t, err, ActionSessionReset, ErrorCodeUpdate,
			UpdateSubcodeMalformedAttributeList, AttrMPUnreachNLRI)
	})
}

func TestRFC7606ASPathCountMismatch(t *testing.T) {
	t.Run("declared AS count exceeds available two-byte values", func(t *testing.T) {
		badPath := []byte{2, 2, 0x00, 0x2a}
		block := tlv(AttrFlagTransitive, AttrASPath, badPath)
		_, err := DecodeMessage(rawUpdate(nil, block, nil), WithASNWidth(2))
		requireBGPError(t, err, ActionTreatAsWithdraw, ErrorCodeUpdate,
			UpdateSubcodeMalformedASPath, AttrASPath)
	})

	t.Run("trailing byte after segment", func(t *testing.T) {
		badPath := []byte{2, 1, 0xfd, 0xe9, 0x02}
		block := tlv(AttrFlagTransitive, AttrASPath, badPath)
		_, err := DecodeMessage(rawUpdate(nil, block, nil), WithASNWidth(2))
		requireBGPError(t, err, ActionTreatAsWithdraw, ErrorCodeUpdate,
			UpdateSubcodeMalformedASPath, AttrASPath)
	})

	t.Run("four-byte count mismatch", func(t *testing.T) {
		badPath := []byte{1, 1, 0x00, 0x00, 0x00}
		block := tlv(AttrFlagTransitive, AttrASPath, badPath)
		_, err := DecodeMessage(rawUpdate(nil, block, nil), WithASNWidth(4))
		requireBGPError(t, err, ActionTreatAsWithdraw, ErrorCodeUpdate,
			UpdateSubcodeMalformedASPath, AttrASPath)
	})
}

func TestRFC7606InvalidNLRIResets(t *testing.T) {
	t.Run("IPv4 prefix length 33", func(t *testing.T) {
		_, err := DecodeMessage(rawUpdate(nil, nil, []byte{33, 0, 0, 0, 0}))
		requireBGPError(t, err, ActionSessionReset, ErrorCodeUpdate,
			UpdateSubcodeInvalidNetworkField, 0)
	})

	t.Run("IPv4 prefix bytes truncated", func(t *testing.T) {
		_, err := DecodeMessage(rawUpdate(nil, nil, []byte{24, 1, 2}))
		requireBGPError(t, err, ActionSessionReset, ErrorCodeUpdate,
			UpdateSubcodeInvalidNetworkField, 0)
	})

	t.Run("IPv6 MP prefix length 129", func(t *testing.T) {
		value := minimalMPReachValue(AFIIPv6, SAFIUnicast, make([]byte, 16),
			append([]byte{129}, make([]byte, 16)...))
		block := tlv(AttrFlagOptional|AttrFlagTransitive, AttrMPReachNLRI, value)
		_, err := DecodeMessage(rawUpdate(nil, block, nil))
		requireBGPError(t, err, ActionSessionReset, ErrorCodeUpdate,
			UpdateSubcodeInvalidNetworkField, AttrMPReachNLRI)
	})

	t.Run("outer length contradiction resets", func(t *testing.T) {
		wire := appendHeader(nil, TypeUpdate, 0)
		wire = append(wire, 0, 0)   // Withdrawn Routes Length
		wire = append(wire, 0, 100) // Total Path Attribute Length
		binaryPutLength(wire)
		_, err := DecodeMessage(wire)
		requireBGPError(t, err, ActionSessionReset, ErrorCodeUpdate,
			UpdateSubcodeMalformedAttributeList, 0)
	})
}

func TestRFC7606StrongestErrorWins(t *testing.T) {
	badASPath := tlv(AttrFlagTransitive, AttrASPath, []byte{2, 2, 0, 1})
	mpValue := minimalMPReachValue(AFIIPv4, SAFIUnicast, []byte{1, 2, 3, 4}, nil)
	mpAttr := tlv(AttrFlagOptional|AttrFlagTransitive, AttrMPReachNLRI, mpValue)
	block := append(badASPath, mpAttr...)
	block = append(block, mpAttr...)
	_, err := DecodeMessage(rawUpdate(nil, block, nil), WithASNWidth(2))
	requireBGPError(t, err, ActionSessionReset, ErrorCodeUpdate,
		UpdateSubcodeMalformedAttributeList, AttrMPReachNLRI)
}

func TestNotificationEncoding(t *testing.T) {
	wire, err := EncodeNotification(ErrorCodeUpdate, UpdateSubcodeMalformedASPath, []byte{2, 2})
	if err != nil {
		t.Fatal(err)
	}
	message, err := DecodeMessage(wire)
	if err != nil {
		t.Fatal(err)
	}
	if message.Notification.Code != ErrorCodeUpdate ||
		message.Notification.Subcode != UpdateSubcodeMalformedASPath ||
		string(message.Notification.Data) != string([]byte{2, 2}) {
		t.Fatalf("bad notification: %#v", message.Notification)
	}
	if IsTreatAsWithdraw(updateError(UpdateSubcodeMalformedASPath, AttrASPath, ActionTreatAsWithdraw, "")) != true {
		t.Fatal("classifier did not recognize treat-as-withdraw")
	}
	if IsSessionReset(updateError(UpdateSubcodeInvalidNetworkField, 0, ActionSessionReset, "")) != true {
		t.Fatal("classifier did not recognize session reset")
	}
}

func binaryPutLength(wire []byte) {
	wire[16] = byte(len(wire) >> 8)
	wire[17] = byte(len(wire))
}
