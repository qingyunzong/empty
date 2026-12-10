package bgp

import (
	"encoding/binary"
	"fmt"
)

// Update is a BGP UPDATE message. Withdrawn and NLRI are IPv4 unicast
// prefixes; other address families travel in MPReach/MPUnreach
// attributes inside Attrs.
type Update struct {
	Withdrawn []Prefix
	Attrs     []PathAttr
	NLRI      []Prefix
}

func (Update) Type() Type { return UpdateMsg }

func unmarshalUpdate(body []byte) (Message, error) {
	c := &cursor{b: body}
	wlen := int(c.u16())
	if c.err != nil {
		return nil, fmt.Errorf("%w: UPDATE withdrawn-routes length", ErrTruncated)
	}
	wbytes := c.take(wlen)
	if c.err != nil {
		return nil, fmt.Errorf("%w: withdrawn routes length %d exceeds message", ErrLength, wlen)
	}
	withdrawn, err := decodePrefixes(&cursor{b: wbytes}, 32)
	if err != nil {
		return nil, fmt.Errorf("withdrawn routes: %w", err)
	}
	alen := int(c.u16())
	if c.err != nil {
		return nil, fmt.Errorf("%w: UPDATE path-attribute length", ErrTruncated)
	}
	abytes := c.take(alen)
	if c.err != nil {
		return nil, fmt.Errorf("%w: withdrawn (%d) + attribute (%d) lengths exceed message of %d bytes",
			ErrLength, wlen, alen, len(body))
	}
	attrs, err := parseAttributes(abytes)
	if err != nil {
		return nil, err
	}
	nlri, err := decodePrefixes(c, 32)
	if err != nil {
		return nil, fmt.Errorf("nlri: %w", err)
	}
	u := Update{Withdrawn: withdrawn, Attrs: attrs, NLRI: nlri}
	if err := u.validate(); err != nil {
		return nil, err
	}
	return u, nil
}

// validate enforces the RFC 4271 mandatory-attribute rules: routes
// announced in NLRI or MP_REACH require ORIGIN and AS_PATH, and
// IPv4 NLRI additionally require NEXT_HOP.
func (u Update) validate() error {
	if len(u.NLRI) == 0 && !u.has(AttrMPReachNLRI) {
		return nil
	}
	if !u.has(AttrOrigin) {
		return fmt.Errorf("%w: ORIGIN", ErrMissingAttr)
	}
	if !u.has(AttrASPath) {
		return fmt.Errorf("%w: AS_PATH", ErrMissingAttr)
	}
	if len(u.NLRI) > 0 && !u.has(AttrNextHop) {
		return fmt.Errorf("%w: NEXT_HOP", ErrMissingAttr)
	}
	return nil
}

func (u Update) has(code uint8) bool {
	for _, a := range u.Attrs {
		if a.Code == code {
			return true
		}
	}
	return false
}

// Attr returns the first attribute with the given code, if present.
func (u Update) Attr(code uint8) (PathAttr, bool) {
	for _, a := range u.Attrs {
		if a.Code == code {
			return a, true
		}
	}
	return PathAttr{}, false
}

func (u Update) marshalBody() ([]byte, error) {
	if err := u.validate(); err != nil {
		return nil, err
	}
	var out []byte
	wd, err := appendPrefixes(nil, u.Withdrawn)
	if err != nil {
		return nil, fmt.Errorf("withdrawn routes: %w", err)
	}
	if len(wd) > 0xffff {
		return nil, fmt.Errorf("%w: withdrawn routes block of %d bytes", ErrTooLarge, len(wd))
	}
	out = binary.BigEndian.AppendUint16(out, uint16(len(wd)))
	out = append(out, wd...)
	var ab []byte
	for _, a := range u.Attrs {
		if ab, err = appendAttr(ab, a); err != nil {
			return nil, err
		}
	}
	if len(ab) > 0xffff {
		return nil, fmt.Errorf("%w: path attribute block of %d bytes", ErrTooLarge, len(ab))
	}
	out = binary.BigEndian.AppendUint16(out, uint16(len(ab)))
	out = append(out, ab...)
	nlri, err := appendPrefixes(out, u.NLRI)
	if err != nil {
		return nil, fmt.Errorf("nlri: %w", err)
	}
	return nlri, nil
}
