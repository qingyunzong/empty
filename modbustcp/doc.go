// Package modbustcp provides allocation-conscious Modbus TCP ADU framing and
// Modbus PDU encoding and decoding.
//
// Framer accepts arbitrary TCP read fragments, including partial and
// back-to-back frames. It validates the MBAP protocol identifier and length
// before indexing the payload, so malformed input returns an error instead of
// panicking. A Framer must not be reused after an error unless Reset is called.
//
// For bufio-based readers, ScanADU can be used as bufio.SplitFunc. For custom
// streaming loops, SplitADU exposes the same stateless frame boundary logic.
//
// PDU decoders take a Direction because many Modbus function codes have
// different request and response layouts. Exception responses are represented
// by ExceptionResponse and are only accepted in the response direction.
package modbustcp
