package mcodec

// Binary protocol opcodes as defined by the Memcached binary protocol,
// including the modern Meta binary opcodes (0xA0-0xA7) and every Quiet
// variant. Values are taken from the memcached opcode table.
const (
	OpGet                uint8 = 0x00
	OpSet                uint8 = 0x01
	OpAdd                uint8 = 0x02
	OpReplace            uint8 = 0x03
	OpDelete             uint8 = 0x04
	OpIncrement          uint8 = 0x05
	OpDecrement          uint8 = 0x06
	OpQuit               uint8 = 0x07
	OpFlush              uint8 = 0x08
	OpGetQ               uint8 = 0x09
	OpNoop               uint8 = 0x0a
	OpVersion            uint8 = 0x0b
	OpGetK               uint8 = 0x0c
	OpGetKQ              uint8 = 0x0d
	OpAppend             uint8 = 0x0e
	OpPrepend            uint8 = 0x0f
	OpStat               uint8 = 0x10
	OpSetQ               uint8 = 0x11
	OpAddQ               uint8 = 0x12
	OpReplaceQ           uint8 = 0x13
	OpDeleteQ            uint8 = 0x14
	OpIncrementQ         uint8 = 0x15
	OpDecrementQ         uint8 = 0x16
	OpQuitQ              uint8 = 0x17
	OpFlushQ             uint8 = 0x18
	OpAppendQ            uint8 = 0x19
	OpPrependQ           uint8 = 0x1a
	OpTouch              uint8 = 0x1c
	OpGat                uint8 = 0x1d
	OpGatQ               uint8 = 0x1e
	OpGatK               uint8 = 0x23
	OpGatKQ              uint8 = 0x24
	OpSaslListMechs      uint8 = 0x20
	OpSaslAuth           uint8 = 0x21
	OpSaslStep           uint8 = 0x22
	OpRGet               uint8 = 0x30
	OpRSet               uint8 = 0x31
	OpRSetQ              uint8 = 0x32
	OpRAppend            uint8 = 0x33
	OpRAppendQ           uint8 = 0x34
	OpRPrepend           uint8 = 0x35
	OpRPrependQ          uint8 = 0x36
	OpRDelete            uint8 = 0x37
	OpRDeleteQ           uint8 = 0x38
	OpRIncr              uint8 = 0x39
	OpRIncrQ             uint8 = 0x3a
	OpRDecr              uint8 = 0x3b
	OpRDecrQ             uint8 = 0x3c
	OpSetVBucket         uint8 = 0x3d
	OpGetVBucket         uint8 = 0x3e
	OpDelVBucket         uint8 = 0x3f
	OpTAPConnect         uint8 = 0x40
	OpTAPMutation        uint8 = 0x41
	OpTAPDelete          uint8 = 0x42
	OpTAPFlush           uint8 = 0x43
	OpTAPOpaque          uint8 = 0x44
	OpTAPVBucketSet      uint8 = 0x45
	OpTAPCheckpointStart uint8 = 0x46
	OpTAPCheckpointEnd   uint8 = 0x47
	OpGetMeta            uint8 = 0xa0
	OpGetMetaQ           uint8 = 0xa1
	OpSetMeta            uint8 = 0xa2
	OpSetMetaQ           uint8 = 0xa3
	OpDelMeta            uint8 = 0xa4
	OpDelMetaQ           uint8 = 0xa5
	OpArithMeta          uint8 = 0xa6
	OpArithMetaQ         uint8 = 0xa7
)

// OpcodeInfo describes a known binary opcode.
type OpcodeInfo struct {
	Name  string
	Quiet bool
}

// opcodeNames covers every opcode the codec recognizes. Unknown opcodes are
// still parsed generically; LookupOpcode simply reports them as unknown.
var opcodeTable = [256]OpcodeInfo{
	OpGet:                {Name: "GET", Quiet: false},
	OpSet:                {Name: "SET", Quiet: false},
	OpAdd:                {Name: "ADD", Quiet: false},
	OpReplace:            {Name: "REPLACE", Quiet: false},
	OpDelete:             {Name: "DELETE", Quiet: false},
	OpIncrement:          {Name: "INCREMENT", Quiet: false},
	OpDecrement:          {Name: "DECREMENT", Quiet: false},
	OpQuit:               {Name: "QUIT", Quiet: false},
	OpFlush:              {Name: "FLUSH", Quiet: false},
	OpGetQ:               {Name: "GETQ", Quiet: true},
	OpNoop:               {Name: "NOOP", Quiet: false},
	OpVersion:            {Name: "VERSION", Quiet: false},
	OpGetK:               {Name: "GETK", Quiet: false},
	OpGetKQ:              {Name: "GETKQ", Quiet: true},
	OpAppend:             {Name: "APPEND", Quiet: false},
	OpPrepend:            {Name: "PREPEND", Quiet: false},
	OpStat:               {Name: "STAT", Quiet: false},
	OpSetQ:               {Name: "SETQ", Quiet: true},
	OpAddQ:               {Name: "ADDQ", Quiet: true},
	OpReplaceQ:           {Name: "REPLACEQ", Quiet: true},
	OpDeleteQ:            {Name: "DELETEQ", Quiet: true},
	OpIncrementQ:         {Name: "INCREMENTQ", Quiet: true},
	OpDecrementQ:         {Name: "DECREMENTQ", Quiet: true},
	OpQuitQ:              {Name: "QUITQ", Quiet: true},
	OpFlushQ:             {Name: "FLUSHQ", Quiet: true},
	OpAppendQ:            {Name: "APPENDQ", Quiet: true},
	OpPrependQ:           {Name: "PREPENDQ", Quiet: true},
	OpTouch:              {Name: "TOUCH", Quiet: false},
	OpGat:                {Name: "GAT", Quiet: false},
	OpGatQ:               {Name: "GATQ", Quiet: true},
	OpSaslListMechs:      {Name: "SASL_LIST_MECHS", Quiet: false},
	OpSaslAuth:           {Name: "SASL_AUTH", Quiet: false},
	OpSaslStep:           {Name: "SASL_STEP", Quiet: false},
	OpGatK:               {Name: "GATK", Quiet: false},
	OpGatKQ:              {Name: "GATKQ", Quiet: true},
	OpRGet:               {Name: "RGET", Quiet: false},
	OpRSet:               {Name: "RSET", Quiet: false},
	OpRSetQ:              {Name: "RSETQ", Quiet: true},
	OpRAppend:            {Name: "RAPPEND", Quiet: false},
	OpRAppendQ:           {Name: "RAPPENDQ", Quiet: true},
	OpRPrepend:           {Name: "RPREPEND", Quiet: false},
	OpRPrependQ:          {Name: "RPREPENDQ", Quiet: true},
	OpRDelete:            {Name: "RDELETE", Quiet: false},
	OpRDeleteQ:           {Name: "RDELETEQ", Quiet: true},
	OpRIncr:              {Name: "RINCR", Quiet: false},
	OpRIncrQ:             {Name: "RINCRQ", Quiet: true},
	OpRDecr:              {Name: "RDECR", Quiet: false},
	OpRDecrQ:             {Name: "RDECRQ", Quiet: true},
	OpSetVBucket:         {Name: "SET_VBUCKET", Quiet: false},
	OpGetVBucket:         {Name: "GET_VBUCKET", Quiet: false},
	OpDelVBucket:         {Name: "DEL_VBUCKET", Quiet: false},
	OpTAPConnect:         {Name: "TAP_CONNECT", Quiet: false},
	OpTAPMutation:        {Name: "TAP_MUTATION", Quiet: false},
	OpTAPDelete:          {Name: "TAP_DELETE", Quiet: false},
	OpTAPFlush:           {Name: "TAP_FLUSH", Quiet: false},
	OpTAPOpaque:          {Name: "TAP_OPAQUE", Quiet: false},
	OpTAPVBucketSet:      {Name: "TAP_VBUCKET_SET", Quiet: false},
	OpTAPCheckpointStart: {Name: "TAP_CHECKPOINT_START", Quiet: false},
	OpTAPCheckpointEnd:   {Name: "TAP_CHECKPOINT_END", Quiet: false},
	OpGetMeta:            {Name: "GET_META", Quiet: false},
	OpGetMetaQ:           {Name: "GET_METAQ", Quiet: true},
	OpSetMeta:            {Name: "SET_META", Quiet: false},
	OpSetMetaQ:           {Name: "SET_METAQ", Quiet: true},
	OpDelMeta:            {Name: "DEL_META", Quiet: false},
	OpDelMetaQ:           {Name: "DEL_METAQ", Quiet: true},
	OpArithMeta:          {Name: "ARITH_META", Quiet: false},
	OpArithMetaQ:         {Name: "ARITH_METAQ", Quiet: true},
}

// LookupOpcode returns the descriptor of a binary opcode and whether it is
// known to the codec. Unknown opcodes decode successfully but report ok=false.
func LookupOpcode(opcode uint8) (info OpcodeInfo, ok bool) {
	info = opcodeTable[opcode]
	return info, info.Name != ""
}

// IsQuietOpcode reports whether opcode is a Quiet variant.
func IsQuietOpcode(opcode uint8) bool {
	return opcodeTable[opcode].Quiet
}

// Binary response status codes.
const (
	StatusNoErr         uint16 = 0x0000
	StatusKeyNotFound   uint16 = 0x0001
	StatusKeyExists     uint16 = 0x0002
	StatusValueTooLarge uint16 = 0x0003
	StatusInvalidArgs   uint16 = 0x0004
	StatusItemNotStored uint16 = 0x0005
	StatusNonNumeric    uint16 = 0x0006
	StatusVbucketOther  uint16 = 0x0007
	StatusNotMyVBucket  uint16 = 0x0008
	StatusUnknownCmd    uint16 = 0x0081
	StatusOutOfMemory   uint16 = 0x0082
	StatusNotSupported  uint16 = 0x0083
	StatusInternalError uint16 = 0x0084
	StatusBusy          uint16 = 0x0085
	StatusTmpFailure    uint16 = 0x0086
)

var statusNames = map[uint16]string{
	StatusNoErr:         "NO_ERROR",
	StatusKeyNotFound:   "KEY_NOT_FOUND",
	StatusKeyExists:     "KEY_EXISTS",
	StatusValueTooLarge: "VALUE_TOO_LARGE",
	StatusInvalidArgs:   "INVALID_ARGUMENTS",
	StatusItemNotStored: "ITEM_NOT_STORED",
	StatusNonNumeric:    "INC_DEC_ON_NON_NUMERIC_VALUE",
	StatusVbucketOther:  "VBUCKET_BELONGS_TO_OTHER_SERVER",
	StatusNotMyVBucket:  "NOT_MY_VBUCKET",
	StatusUnknownCmd:    "UNKNOWN_COMMAND",
	StatusOutOfMemory:   "OUT_OF_MEMORY",
	StatusNotSupported:  "NOT_SUPPORTED",
	StatusInternalError: "INTERNAL_ERROR",
	StatusBusy:          "BUSY",
	StatusTmpFailure:    "TEMPORARY_FAILURE",
}

// LookupStatus returns the symbolic name of a binary response status.
func LookupStatus(status uint16) (name string, ok bool) {
	name, ok = statusNames[status]
	return name, ok
}
