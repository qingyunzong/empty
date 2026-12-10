package msrp

type Message struct {
	ID      string
	Headers []Header
	Body    []byte
}

type Event struct {
	Frame   *Frame
	Message *Message
	Aborted bool
}

type Session struct {
	decoder *Decoder
	limits  Limits
	states  map[string]*messageState
	memory  int
	err     error
}

type messageState struct {
	id      string
	headers []Header
	body    []byte
	next    int
	total   int
}

func NewSession(limits Limits) *Session {
	return &Session{
		decoder: NewDecoder(limits),
		limits:  normalizeLimits(limits),
		states:  make(map[string]*messageState),
	}
}

func (s *Session) Feed(input []byte) ([]Event, error) {
	if s.err != nil {
		return nil, s.err
	}
	frames, err := s.decoder.Feed(input)
	if err != nil {
		s.err = err
		return nil, err
	}
	events := make([]Event, 0, len(frames))
	for _, frame := range frames {
		event, err := s.process(frame)
		if err != nil {
			s.releaseAll()
			s.err = err
			return nil, err
		}
		events = append(events, event)
	}
	return events, nil
}

func (s *Session) Err() error {
	return s.err
}

func (s *Session) Reset() {
	s.decoder.Reset()
	s.states = make(map[string]*messageState)
	s.memory = 0
	s.err = nil
}

func (s *Session) releaseAll() {
	for id, state := range s.states {
		s.memory -= cap(state.body)
		delete(s.states, id)
	}
}

func (s *Session) process(frame *Frame) (Event, error) {
	messageID := frame.MessageID()
	if messageID == "" || countHeader(frame.Headers, "Message-ID") != 1 {
		return Event{}, ErrMissingMessageID
	}

	if frame.IsAbort() {
		if frame.ByteRange == nil || frame.ByteRange.Start != 1 || frame.ByteRange.End != 0 || frame.ByteRange.Total != 0 || len(frame.Body) != 0 {
			return Event{}, ErrInvalidByteRange
		}
		state := s.states[messageID]
		if state != nil {
			s.memory -= cap(state.body)
			delete(s.states, messageID)
		}
		return Event{Frame: frame, Aborted: true}, nil
	}

	if frame.ByteRange == nil {
		return Event{}, ErrMissingByteRange
	}
	byteRange := frame.ByteRange
	if err := validateByteRangeShape(byteRange); err != nil {
		return Event{}, err
	}

	state := s.states[messageID]
	if byteRange.Start == 1 {
		if state != nil {
			return Event{}, ErrOverlappingByteRange
		}
		if byteRange.Total > s.limits.MaxSessionBytes {
			return Event{}, ErrSessionMemoryLimit
		}
		state = &messageState{
			id:      messageID,
			headers: messageHeaders(frame.Headers),
			body:    make([]byte, 0, byteRange.Total),
			next:    1,
			total:   byteRange.Total,
		}
		s.states[messageID] = state
		s.memory += cap(state.body)
	} else {
		if state == nil || state.total != byteRange.Total || state.next != byteRange.Start {
			return Event{}, ErrOverlappingByteRange
		}
	}

	if s.memory > s.limits.MaxSessionBytes {
		return Event{}, ErrSessionMemoryLimit
	}
	expectedLength := byteRange.End - byteRange.Start + 1
	if byteRange.Total == 0 {
		expectedLength = 0
	}
	if expectedLength != len(frame.Body) {
		return Event{}, ErrInvalidByteRange
	}

	isFinal := byteRange.Total == 0 || byteRange.End == byteRange.Total
	if isFinal != frame.IsComplete() {
		return Event{}, ErrInconsistentContinuation
	}
	if !isFinal && frame.EndFlag != '+' {
		return Event{}, ErrInconsistentContinuation
	}
	if isFinal && frame.EndFlag != '$' {
		return Event{}, ErrInconsistentContinuation
	}

	state.body = append(state.body, frame.Body...)
	state.next = byteRange.End + 1
	event := Event{Frame: frame}
	if isFinal {
		if len(state.body) != state.total || state.next != state.total+1 {
			return Event{}, ErrOverlappingByteRange
		}
		event.Message = &Message{
			ID:      state.id,
			Headers: state.headers,
			Body:    state.body,
		}
		s.memory -= cap(state.body)
		delete(s.states, state.id)
	}
	return event, nil
}

func normalizeLimits(limits Limits) Limits {
	if limits.MaxHeaderBytes <= 0 {
		limits.MaxHeaderBytes = defaultMaxHeader
	}
	if limits.MaxBodyBytes <= 0 {
		limits.MaxBodyBytes = MaxSessionMemory - reserveMemory
	}
	if limits.MaxSessionBytes <= 0 {
		limits.MaxSessionBytes = MaxSessionMemory
	}
	if limits.MaxBufferBytes <= 0 {
		limits.MaxBufferBytes = limits.MaxSessionBytes - 2048
	}
	return limits
}

func countHeader(headers []Header, name string) int {
	count := 0
	for _, header := range headers {
		if equalFold(header.Name, name) {
			count++
		}
	}
	return count
}

func messageHeaders(headers []Header) []Header {
	result := make([]Header, 0, len(headers))
	for _, header := range headers {
		if equalFold(header.Name, "Message-ID") || equalFold(header.Name, "Byte-Range") {
			continue
		}
		result = append(result, header)
	}
	return result
}
