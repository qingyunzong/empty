package natswire

import "encoding/json"

// frameError is an internal, allocation-light validation failure.
type frameError struct {
	Kind   ErrorKind
	detail string
}

func (e *frameError) Error() string { return e.detail }

func errMalformed(detail string) *frameError {
	return &frameError{Kind: KindMalformed, detail: detail}
}

// parseControlLine validates one control line (without CRLF) and returns a
// partially populated Message plus the number of payload bytes still
// required. bodyNeed == 0 marks a body-less operation.
func (d *Decoder) parseControlLine(line []byte) (msg *Message, op Op, bodyNeed int, kind ErrorKind, perr *frameError) {
	if len(line) == 0 {
		return nil, OpUnknown, 0, KindMalformed, errMalformed("empty control line")
	}
	op, verbWidth := identifyOp(line)
	if op == OpUnknown {
		return nil, OpUnknown, 0, KindUnknownOperation,
			errMalformed("unknown operation verb")
	}
	msg = &Message{Op: op}

	switch op {
	case OpConnect, OpInfo:
		arg, ok := singleArgument(line[verbWidth:])
		if !ok {
			return nil, op, 0, KindMalformed, errMalformed("expected one JSON argument")
		}
		if !json.Valid(arg) {
			return nil, op, 0, KindInvalidJSON, errMalformed("argument is not valid JSON")
		}
		msg.JSON = arg
		return msg, op, 0, 0, nil

	case OpPing, OpPong, OpOK:
		if len(line) != verbWidth {
			return nil, op, 0, KindMalformed, errMalformed("operation takes no arguments")
		}
		return msg, op, 0, 0, nil

	case OpErr:
		arg, ok := singleArgument(line[verbWidth:])
		if !ok || len(arg) < 2 || arg[0] != '\'' || arg[len(arg)-1] != '\'' {
			return nil, op, 0, KindMalformed, errMalformed("expected single-quoted reason")
		}
		reason := arg[1 : len(arg)-1]
		if !isReasonText(reason) {
			return nil, op, 0, KindMalformed, errMalformed("reason contains control bytes")
		}
		msg.ErrText = string(reason)
		return msg, op, 0, 0, nil

	case OpSub:
		tokens, _, ok := splitTokens(line[verbWidth:], 3, 3)
		if !ok {
			return nil, op, 0, KindMalformed, errMalformed("SUB requires subject queue-group sid")
		}
		if !isValidSubSubject(tokens[0]) {
			return nil, op, 0, KindBadSubject, errMalformed("invalid subscription subject")
		}
		if !isValidSubject(tokens[1]) || !isPrintableToken(tokens[2]) {
			return nil, op, 0, KindBadSubject, errMalformed("invalid queue group or sid")
		}
		msg.Subject = string(tokens[0])
		msg.Reply = string(tokens[1])
		msg.SID = string(tokens[2])
		return msg, op, 0, 0, nil

	case OpUnsub:
		tokens, count, ok := splitTokens(line[verbWidth:], 1, 2)
		if !ok {
			return nil, op, 0, KindMalformed, errMalformed("UNSUB requires sid [max_msgs]")
		}
		if !isPrintableToken(tokens[0]) {
			return nil, op, 0, KindMalformed, errMalformed("invalid sid")
		}
		msg.SID = string(tokens[0])
		if count == 2 {
			maxMsgs, ferr := parseDecimal(tokens[1])
			if ferr != nil {
				return nil, op, 0, ferr.Kind, ferr
			}
			msg.MaxMsgs = maxMsgs
			msg.HasMax = true
		}
		return msg, op, 0, 0, nil

	case OpPub, OpMsg:
		tokens, _, ok := splitTokens(line[verbWidth:], 3, 3)
		if !ok {
			return nil, op, 0, KindMalformed, errMalformed("operation requires subject reply length")
		}
		if !isValidSubject(tokens[0]) {
			return nil, op, 0, KindBadSubject, errMalformed("invalid subject")
		}
		if hasWildcard(tokens[0]) {
			return nil, op, 0, KindWildcardNotAllowed,
				errMalformed("wildcard subject is not allowed for delivery")
		}
		if !isValidSubject(tokens[1]) {
			return nil, op, 0, KindBadSubject, errMalformed("invalid reply-to subject")
		}
		total, ferr := parseDecimal(tokens[2])
		if ferr != nil {
			return nil, op, 0, ferr.Kind, ferr
		}
		if total > d.cfg.MaxPayload {
			return nil, op, 0, KindPayloadTooLarge,
				errMalformed("declared payload exceeds MaxPayload")
		}
		msg.Subject = string(tokens[0])
		msg.Reply = string(tokens[1])
		msg.TotalLen = total
		return msg, op, total, 0, nil

	case OpHPub, OpHMsg:
		tokens, _, ok := splitTokens(line[verbWidth:], 4, 4)
		if !ok {
			return nil, op, 0, KindMalformed,
				errMalformed("operation requires subject reply header-length total-length")
		}
		if !isValidSubject(tokens[0]) {
			return nil, op, 0, KindBadSubject, errMalformed("invalid subject")
		}
		if hasWildcard(tokens[0]) {
			return nil, op, 0, KindWildcardNotAllowed,
				errMalformed("wildcard subject is not allowed for delivery")
		}
		if !isValidSubject(tokens[1]) {
			return nil, op, 0, KindBadSubject, errMalformed("invalid reply-to subject")
		}
		headerLen, ferr := parseDecimal(tokens[2])
		if ferr != nil {
			return nil, op, 0, ferr.Kind, ferr
		}
		total, ferr := parseDecimal(tokens[3])
		if ferr != nil {
			return nil, op, 0, ferr.Kind, ferr
		}
		if headerLen > total {
			return nil, op, 0, KindHeaderExceedsTotal,
				errMalformed("header length is greater than total length")
		}
		if total > d.cfg.MaxPayload {
			return nil, op, 0, KindPayloadTooLarge,
				errMalformed("declared payload exceeds MaxPayload")
		}
		msg.Subject = string(tokens[0])
		msg.Reply = string(tokens[1])
		msg.HeaderLen = headerLen
		msg.TotalLen = total
		return msg, op, total, 0, nil
	}

	return nil, op, 0, KindUnknownOperation, errMalformed("unhandled operation")
}

// fillBody attaches an already-buffered payload to its Message and splits
// header frames into Header and Body.
func (d *Decoder) fillBody(msg *Message, op Op, body []byte) *ProtocolError {
	msg.Data = body
	switch op {
	case OpHPub, OpHMsg:
		if msg.HeaderLen > len(body) {
			return &ProtocolError{Kind: KindHeaderExceedsTotal, Op: op,
				base: ErrHeaderExceedsTotal, detail: "header length exceeds buffered payload"}
		}
		msg.Header = body[:msg.HeaderLen]
		msg.Body = body[msg.HeaderLen:]
	}
	return nil
}

// parseDecimal accepts only non-negative decimal integers, rejecting signs,
// spaces, underscores and values that overflow int.
func parseDecimal(token []byte) (int, *frameError) {
	if len(token) == 0 {
		return 0, &frameError{Kind: KindBadLength, detail: "empty numeric field"}
	}
	if token[0] == '-' {
		return 0, &frameError{Kind: KindNegativeLength, detail: "negative length is not allowed"}
	}
	if token[0] == '+' {
		return 0, &frameError{Kind: KindBadLength, detail: "explicit sign is not allowed"}
	}
	const maxInt = int64(^uint(0) >> 1)
	var value int64
	for _, b := range token {
		if b < '0' || b > '9' {
			return 0, &frameError{Kind: KindBadLength, detail: "numeric field contains non-decimal byte"}
		}
		digit := int64(b - '0')
		if value > (maxInt-digit)/10 {
			return 0, &frameError{Kind: KindBadLength, detail: "numeric field overflows int"}
		}
		value = value*10 + digit
	}
	return int(value), nil
}

// singleArgument returns the bytes after the verb separator, requiring
// exactly one leading space and a non-empty argument without NUL bytes.
func singleArgument(rest []byte) ([]byte, bool) {
	if len(rest) < 2 || rest[0] != ' ' || rest[1] == ' ' {
		return nil, false
	}
	arg := rest[1:]
	for _, b := range arg {
		if b == 0 {
			return nil, false
		}
	}
	return arg, true
}

// tokenSet is a stack-resident token holder; NATS control lines carry at
// most four space-separated arguments.
type tokenSet [4][]byte

// splitTokens splits rest into space-separated tokens after a mandatory
// leading space and requires minTokens..maxTokens non-empty tokens. Every
// token must be printable, so double spaces and trailing spaces fail.
func splitTokens(rest []byte, minTokens, maxTokens int) (tokenSet, int, bool) {
	if len(rest) < 2 || rest[0] != ' ' || rest[1] == ' ' {
		return tokenSet{}, 0, false
	}
	var tokens tokenSet
	count := 0
	start := 1
	for i := 1; i <= len(rest); i++ {
		if i != len(rest) && rest[i] != ' ' {
			continue
		}
		token := rest[start:i]
		if !isPrintableToken(token) {
			return tokenSet{}, 0, false
		}
		if count >= maxTokens {
			return tokenSet{}, 0, false
		}
		tokens[count] = token
		count++
		start = i + 1
	}
	return tokens, count, count >= minTokens
}
