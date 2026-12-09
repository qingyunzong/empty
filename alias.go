// Package pcep is the module-root import alias for the implementation in
// ./pcep. The canonical, dependency-free implementation lives in the pcep
// subpackage; this file re-exports its public API for callers that import
// prescreen.local/ps-d9249f2dc1 directly.
package pcep

import (
	"io"
	"net"

	core "prescreen.local/ps-d9249f2dc1/pcep"
)

type ErrorCode = core.ErrorCode
type Error = core.Error
type MessageType = core.MessageType
type Header = core.Header
type ObjectHeader = core.ObjectHeader
type Message = core.Message
type Object = core.Object
type PathRequest = core.PathRequest
type RP = core.RP
type Endpoints = core.Endpoints
type LSPA = core.LSPA
type Route = core.Route
type Subobject = core.Subobject
type TLV = core.TLV
type RequestConfig = core.RequestConfig
type Reader = core.Reader
type StreamDecoder = core.StreamDecoder
type PathMessage = core.PathMessage
type PathHop = core.PathHop

const (
	HeaderSize       = core.HeaderSize
	ObjectHeaderSize = core.ObjectHeaderSize
	Version1         = core.Version1
	MaxMessageLength = core.MaxMessageLength
)

const (
	MessageOpen         = core.MessageOpen
	MessageKeepalive    = core.MessageKeepalive
	MessagePCReq        = core.MessagePCReq
	MessagePCRep        = core.MessagePCRep
	MessageNotification = core.MessageNotification
	MessageError        = core.MessageError
	MessageClose        = core.MessageClose
	MessagePCMonReq     = core.MessagePCMonReq
	MessagePCMonRep     = core.MessagePCMonRep
	MessageReport       = core.MessageReport
	MessageUpdate       = core.MessageUpdate
)

const (
	ClassOpen          = core.ClassOpen
	ClassRP            = core.ClassRP
	ClassNoPath        = core.ClassNoPath
	ClassEndPoints     = core.ClassEndPoints
	ClassBandwidth     = core.ClassBandwidth
	ClassMetric        = core.ClassMetric
	ClassERO           = core.ClassERO
	ClassRRO           = core.ClassRRO
	ClassLSPA          = core.ClassLSPA
	ClassIRO           = core.ClassIRO
	ClassSVEC          = core.ClassSVEC
	ClassNotification  = core.ClassNotification
	ClassPCEPError     = core.ClassPCEPError
	ClassLoadBalancing = core.ClassLoadBalancing
	ClassClose         = core.ClassClose
)

const (
	ObjectTypeReserved         = core.ObjectTypeReserved
	ObjectTypeRP               = core.ObjectTypeRP
	ObjectTypeEndPointsIPv4    = core.ObjectTypeEndPointsIPv4
	ObjectTypeEndPointsIPv6    = core.ObjectTypeEndPointsIPv6
	ObjectTypeRoute            = core.ObjectTypeRoute
	ObjectTypeLSPA             = core.ObjectTypeLSPA
	RouteSubobjectIPv4Prefix   = core.RouteSubobjectIPv4Prefix
	RouteSubobjectIPv6Prefix   = core.RouteSubobjectIPv6Prefix
	RouteSubobjectUnnumberedID = core.RouteSubobjectUnnumberedID
	RouteSubobjectASNumber     = core.RouteSubobjectASNumber
)

const (
	CodeShortMessageHeader       = core.CodeShortMessageHeader
	CodeInvalidVersion           = core.CodeInvalidVersion
	CodeMessageLengthTooSmall    = core.CodeMessageLengthTooSmall
	CodeTruncatedMessage         = core.CodeTruncatedMessage
	CodeTrailingBytes            = core.CodeTrailingBytes
	CodeShortObjectHeader        = core.CodeShortObjectHeader
	CodeObjectLengthTooSmall     = core.CodeObjectLengthTooSmall
	CodeObjectLengthAlignment    = core.CodeObjectLengthAlignment
	CodeObjectExceedsMessage     = core.CodeObjectExceedsMessage
	CodeReservedObjectCode       = core.CodeReservedObjectCode
	CodeUnsupportedObjectType    = core.CodeUnsupportedObjectType
	CodeShortRP                  = core.CodeShortRP
	CodeInvalidRequestID         = core.CodeInvalidRequestID
	CodeShortEndpoints           = core.CodeShortEndpoints
	CodeUnsupportedEndpointType  = core.CodeUnsupportedEndpointType
	CodeShortLSPA                = core.CodeShortLSPA
	CodeInvalidPriority          = core.CodeInvalidPriority
	CodeInvalidTLV               = core.CodeInvalidTLV
	CodeShortSubobjectHeader     = core.CodeShortSubobjectHeader
	CodeSubobjectLengthTooSmall  = core.CodeSubobjectLengthTooSmall
	CodeSubobjectLengthAlignment = core.CodeSubobjectLengthAlignment
	CodeSubobjectExceedsObject   = core.CodeSubobjectExceedsObject
	CodeInvalidSubobject         = core.CodeInvalidSubobject
	CodeWrongMessageType         = core.CodeWrongMessageType
	CodeMissingRP                = core.CodeMissingRP
	CodeMissingEndpoints         = core.CodeMissingEndpoints
)

var ErrInvalid = core.ErrInvalid

func ParseHeader(data []byte) (Header, error) { return core.ParseHeader(data) }
func Parse(data []byte) (*Message, error)     { return core.Parse(data) }
func DecodeMessage(data []byte) (*Message, int, error) {
	return core.DecodeMessage(data)
}
func ParsePathRequest(data []byte) (*PathRequest, error) { return core.ParsePathRequest(data) }
func Validate(data []byte) error                         { return core.Validate(data) }

func ParsePathMessage(data []byte) (PathMessage, error) { return core.ParsePathMessage(data) }
func DecodePathMessage(message *PathMessage, data []byte) error {
	return core.DecodePathMessage(message, data)
}

func DecodeRP(body []byte) (*RP, error) { return core.DecodeRP(body) }
func DecodeEndpoints(objectType uint8, body []byte) (*Endpoints, error) {
	return core.DecodeEndpoints(objectType, body)
}
func DecodeLSPA(body []byte) (*LSPA, error)   { return core.DecodeLSPA(body) }
func DecodeRoute(body []byte) (*Route, error) { return core.DecodeRoute(body) }
func DecodeTLVs(data []byte) ([]TLV, error)   { return core.DecodeTLVs(data) }

func EncodeMessage(messageType MessageType, objects ...[]byte) ([]byte, error) {
	return core.EncodeMessage(messageType, objects...)
}
func EncodePCReq(config RequestConfig) ([]byte, error) { return core.EncodePCReq(config) }
func ValidPathRequestFixture(requestID uint32) ([]byte, error) {
	return core.ValidPathRequestFixture(requestID)
}

func NewReader(source io.Reader) *Reader { return core.NewReader(source) }
func NewStreamDecoder() *StreamDecoder   { return core.NewStreamDecoder() }

func NewIPv4Subobject(loose bool, address net.IP, prefixLength uint8) (Subobject, error) {
	return core.NewIPv4Subobject(loose, address, prefixLength)
}

func NewASNumberSubobject(loose bool, asNumber uint16) Subobject {
	return core.NewASNumberSubobject(loose, asNumber)
}
func NewUnnumberedInterfaceSubobject(loose bool, interfaceID uint32) Subobject {
	return core.NewUnnumberedInterfaceSubobject(loose, interfaceID)
}
