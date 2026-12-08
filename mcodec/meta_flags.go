package mcodec

// Flag arity tables cover the Meta Text flag letters used on request and
// response lines. Letters not present in a table are rejected unless the
// decoder runs in PermissiveFlags mode.
var (
	requestFlagArity  [128]FlagArity
	responseFlagArity [128]FlagArity
	requestFlagKnown  [128]bool
	responseFlagKnown [128]bool
)

func init() {
	// Request flags (mg/ms/md/ma/mn/me/de ...).
	for _, e := range []struct {
		letter byte
		arity  FlagArity
	}{
		{'c', ArityValue}, // compare CAS id
		{'O', ArityValue}, // opaque value
		{'f', ArityNone},  // fail / not-found
		{'h', ArityNone},  // hit indicator request
		{'k', ArityNone},  // return key
		{'l', ArityNone},  // lock
		{'o', ArityValue}, // optimistic CAS
		{'q', ArityNone},  // quiet
		{'t', ArityValue}, // TTL
		{'v', ArityValue}, // value size
		{'C', ArityValue}, // CAS value
		{'N', ArityNone},  // skip reply
		{'T', ArityNone},  // transactional
		{'u', ArityNone},  // use existing TTL
		{'b', ArityFlex},  // base exponent (arith)
		{'D', ArityFlex},  // delta (arith)
		{'E', ArityFlex},  // default value (arith)
		{'J', ArityFlex},  // jump back (arith)
		{'M', ArityFlex},  // meta (arith)
		{'e', ArityFlex},  // extended arith semantics
		{'P', ArityFlex},  // arith path option
		{'R', ArityFlex},  // arith recurse option
	} {
		requestFlagArity[e.letter] = e.arity
		requestFlagKnown[e.letter] = true
	}

	// Response flags (HD/NS/EX/MF/VA/MN/ME/EN ...).
	for _, e := range []struct {
		letter byte
		arity  FlagArity
	}{
		{'W', ArityValue}, // window / client-side cache window
		{'Z', ArityValue}, // cookie
		{'X', ArityValue}, // stream/count value
		{'m', ArityFlex},  // mutation marker
		{'n', ArityNone},  // key not present
		{'k', ArityNone},  // key returned
		{'t', ArityValue}, // TTL returned
		{'O', ArityValue}, // opaque echoed
		{'c', ArityValue}, // CAS returned
		{'h', ArityNone},  // hit
		{'l', ArityNone},  // locked
		{'s', ArityValue}, // size
		{'w', ArityNone},  // won/quiet marker
		{'U', ArityNone},  // use/unknown boolean
		{'v', ArityValue}, // value size
		{'C', ArityValue}, // CAS value
		{'q', ArityNone},  // quiet echo
	} {
		responseFlagArity[e.letter] = e.arity
		responseFlagKnown[e.letter] = true
	}
}

func flagKnown(kind FrameKind, letter byte) bool {
	if letter >= 128 {
		return false
	}
	if kind == KindRequest {
		return requestFlagKnown[letter]
	}
	return responseFlagKnown[letter]
}

func flagArity(kind FrameKind, letter byte) FlagArity {
	if letter >= 128 {
		return ArityNone
	}
	if kind == KindRequest {
		return requestFlagArity[letter]
	}
	return responseFlagArity[letter]
}
