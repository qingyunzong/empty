package binlog

import "fmt"

// EventType is the one-byte MySQL binlog event type.
type EventType uint8

// MySQL binlog v4 event types. Unknown types are retained as GenericEvent
// values; the framing layer can still skip them using event_size.
const (
	UNKNOWN_EVENT             EventType = 0
	START_EVENT_V3            EventType = 1
	QUERY_EVENT               EventType = 2
	STOP_EVENT                EventType = 3
	ROTATE_EVENT              EventType = 4
	INTVAR_EVENT              EventType = 5
	LOAD_EVENT                EventType = 6
	SLAVE_EVENT               EventType = 7
	CREATE_FILE_EVENT         EventType = 8
	APPEND_BLOCK_EVENT        EventType = 9
	EXEC_LOAD_EVENT           EventType = 10
	DELETE_FILE_EVENT         EventType = 11
	NEW_LOAD_EVENT            EventType = 12
	RAND_EVENT                EventType = 13
	USER_VAR_EVENT            EventType = 14
	FORMAT_DESCRIPTION_EVENT  EventType = 15
	XID_EVENT                 EventType = 16
	BEGIN_LOAD_QUERY_EVENT    EventType = 17
	EXECUTE_LOAD_QUERY_EVENT  EventType = 18
	TABLE_MAP_EVENT           EventType = 19
	PRE_GA_WRITE_ROWS_EVENT   EventType = 20
	PRE_GA_UPDATE_ROWS_EVENT  EventType = 21
	PRE_GA_DELETE_ROWS_EVENT  EventType = 22
	WRITE_ROWS_EVENT_V1       EventType = 23
	UPDATE_ROWS_EVENT_V1      EventType = 24
	DELETE_ROWS_EVENT_V1      EventType = 25
	INCIDENT_EVENT            EventType = 26
	HEARTBEAT_EVENT           EventType = 27
	IGNORABLE_EVENT           EventType = 28
	ROWS_QUERY_EVENT          EventType = 29
	WRITE_ROWS_EVENT_V2       EventType = 30
	UPDATE_ROWS_EVENT_V2      EventType = 31
	DELETE_ROWS_EVENT_V2      EventType = 32
	GTID_EVENT                EventType = 33
	ANONYMOUS_GTID_EVENT      EventType = 34
	PREVIOUS_GTIDS_EVENT      EventType = 35
	TRANSACTION_CONTEXT_EVENT EventType = 36
	VIEW_CHANGE_EVENT         EventType = 37
	XA_PREPARE_EVENT          EventType = 38
	PARTIAL_UPDATE_ROWS_EVENT EventType = 39
	TRANSACTION_PAYLOAD_EVENT EventType = 40
	HEARTBEAT_LOG_EVENT_V2    EventType = 41
	GTID_TAGGED_EVENT         EventType = 42
)

// CamelCase aliases for callers that prefer Go-style names.
const (
	EventTypeUnknown           = UNKNOWN_EVENT
	EventTypeFormatDescription = FORMAT_DESCRIPTION_EVENT
	EventTypeTableMap          = TABLE_MAP_EVENT
	EventTypeWriteRowsV1       = WRITE_ROWS_EVENT_V1
	EventTypeUpdateRowsV1      = UPDATE_ROWS_EVENT_V1
	EventTypeDeleteRowsV1      = DELETE_ROWS_EVENT_V1
	EventTypeWriteRowsV2       = WRITE_ROWS_EVENT_V2
	EventTypeUpdateRowsV2      = UPDATE_ROWS_EVENT_V2
	EventTypeDeleteRowsV2      = DELETE_ROWS_EVENT_V2
	EventTypeQuery             = QUERY_EVENT
	EventTypeRotate            = ROTATE_EVENT
	EventTypeXID               = XID_EVENT
)

var eventTypeNames = [...]string{
	UNKNOWN_EVENT:             "UNKNOWN_EVENT",
	START_EVENT_V3:            "START_EVENT_V3",
	QUERY_EVENT:               "QUERY_EVENT",
	STOP_EVENT:                "STOP_EVENT",
	ROTATE_EVENT:              "ROTATE_EVENT",
	INTVAR_EVENT:              "INTVAR_EVENT",
	LOAD_EVENT:                "LOAD_EVENT",
	SLAVE_EVENT:               "SLAVE_EVENT",
	CREATE_FILE_EVENT:         "CREATE_FILE_EVENT",
	APPEND_BLOCK_EVENT:        "APPEND_BLOCK_EVENT",
	EXEC_LOAD_EVENT:           "EXEC_LOAD_EVENT",
	DELETE_FILE_EVENT:         "DELETE_FILE_EVENT",
	NEW_LOAD_EVENT:            "NEW_LOAD_EVENT",
	RAND_EVENT:                "RAND_EVENT",
	USER_VAR_EVENT:            "USER_VAR_EVENT",
	FORMAT_DESCRIPTION_EVENT:  "FORMAT_DESCRIPTION_EVENT",
	XID_EVENT:                 "XID_EVENT",
	BEGIN_LOAD_QUERY_EVENT:    "BEGIN_LOAD_QUERY_EVENT",
	EXECUTE_LOAD_QUERY_EVENT:  "EXECUTE_LOAD_QUERY_EVENT",
	TABLE_MAP_EVENT:           "TABLE_MAP_EVENT",
	PRE_GA_WRITE_ROWS_EVENT:   "PRE_GA_WRITE_ROWS_EVENT",
	PRE_GA_UPDATE_ROWS_EVENT:  "PRE_GA_UPDATE_ROWS_EVENT",
	PRE_GA_DELETE_ROWS_EVENT:  "PRE_GA_DELETE_ROWS_EVENT",
	WRITE_ROWS_EVENT_V1:       "WRITE_ROWS_EVENT_V1",
	UPDATE_ROWS_EVENT_V1:      "UPDATE_ROWS_EVENT_V1",
	DELETE_ROWS_EVENT_V1:      "DELETE_ROWS_EVENT_V1",
	INCIDENT_EVENT:            "INCIDENT_EVENT",
	HEARTBEAT_EVENT:           "HEARTBEAT_EVENT",
	IGNORABLE_EVENT:           "IGNORABLE_EVENT",
	ROWS_QUERY_EVENT:          "ROWS_QUERY_EVENT",
	WRITE_ROWS_EVENT_V2:       "WRITE_ROWS_EVENT_V2",
	UPDATE_ROWS_EVENT_V2:      "UPDATE_ROWS_EVENT_V2",
	DELETE_ROWS_EVENT_V2:      "DELETE_ROWS_EVENT_V2",
	GTID_EVENT:                "GTID_EVENT",
	ANONYMOUS_GTID_EVENT:      "ANONYMOUS_GTID_EVENT",
	PREVIOUS_GTIDS_EVENT:      "PREVIOUS_GTIDS_EVENT",
	TRANSACTION_CONTEXT_EVENT: "TRANSACTION_CONTEXT_EVENT",
	VIEW_CHANGE_EVENT:         "VIEW_CHANGE_EVENT",
	XA_PREPARE_EVENT:          "XA_PREPARE_EVENT",
	PARTIAL_UPDATE_ROWS_EVENT: "PARTIAL_UPDATE_ROWS_EVENT",
	TRANSACTION_PAYLOAD_EVENT: "TRANSACTION_PAYLOAD_EVENT",
	HEARTBEAT_LOG_EVENT_V2:    "HEARTBEAT_LOG_EVENT_V2",
	GTID_TAGGED_EVENT:         "GTID_TAGGED_EVENT",
}

func (t EventType) String() string {
	if int(t) < len(eventTypeNames) && eventTypeNames[t] != "" {
		return eventTypeNames[t]
	}
	return fmt.Sprintf("EVENT_TYPE_%d", uint8(t))
}

// IsRows reports whether t is one of the v1/v2 write/update/delete row events.
func (t EventType) IsRows() bool {
	switch t {
	case WRITE_ROWS_EVENT_V1, UPDATE_ROWS_EVENT_V1, DELETE_ROWS_EVENT_V1,
		WRITE_ROWS_EVENT_V2, UPDATE_ROWS_EVENT_V2, DELETE_ROWS_EVENT_V2:
		return true
	default:
		return false
	}
}

// EventHeader is the 19-byte MySQL binlog v4 common header.
type EventHeader struct {
	Timestamp    uint32
	Type         EventType
	ServerID     uint32
	Size         uint32
	NextPosition uint32
	Flags        uint16
}

// Event is implemented by every decoded event. RawBytes returns the complete
// frame, including the common header and any CRC-32 trailer.
type Event interface {
	GetHeader() *EventHeader
	RawBytes() []byte
}

type eventBase struct {
	EventHeader
	Raw              []byte
	Checksum         uint32
	ChecksumVerified bool
}

func (e *eventBase) GetHeader() *EventHeader { return &e.EventHeader }
func (e *eventBase) RawBytes() []byte        { return e.Raw }

// GenericEvent is used for event types without a specialized decoder.
type GenericEvent struct {
	eventBase
	Body []byte
}

// FormatDescriptionEvent describes the binlog format and the post-header
// lengths used by the other event decoders.
type FormatDescriptionEvent struct {
	eventBase
	BinlogVersion     uint16
	ServerVersion     string
	CreateTimestamp   uint32
	HeaderLength      uint8
	PostHeaderLengths []byte
	ChecksumAlgorithm uint8
	ChecksumEnabled   bool
}

// TableMapEvent announces a table and its column encodings. Database, Table,
// ColumnTypes, column metadata, and bitmaps are backed by the event bytes.
type TableMapEvent struct {
	eventBase
	TableID          uint64
	Flags            uint16
	Database         string
	Table            string
	ColumnCount      uint64
	ColumnTypes      []byte
	Columns          []ColumnMetadata
	NullBitmap       []byte
	OptionalMetadata []byte
}

// ColumnMetadata is one decoded table-map column entry. Raw is exactly the
// metadata bytes belonging to this column.
type ColumnMetadata struct {
	Type       byte
	Raw        []byte
	MaxLength  int
	FSP        int
	Bits       int
	Precision  int
	Scale      int
	PackLength int
}

// RowsKind identifies the row operation.
type RowsKind uint8

const (
	RowsWrite RowsKind = iota
	RowsUpdate
	RowsDelete
)

func (k RowsKind) String() string {
	switch k {
	case RowsWrite:
		return "WRITE"
	case RowsUpdate:
		return "UPDATE"
	case RowsDelete:
		return "DELETE"
	default:
		return "UNKNOWN"
	}
}

// RowsVersion is the row-event layout version.
type RowsVersion uint8

const (
	RowsV1 RowsVersion = 1
	RowsV2 RowsVersion = 2
)

// RowsEvent is a decoded WRITE/UPDATE/DELETE rows event. For UPDATE events,
// Updates contains paired before/after images; Rows is used by WRITE and
// DELETE. Table points at the table map that was active for this event.
type RowsEvent struct {
	eventBase
	Kind           RowsKind
	Version        RowsVersion
	TableID        uint64
	Flags          uint16
	ExtraData      []byte
	ColumnCount    int
	ColumnsPresent []byte
	ColumnsUpdate  []byte
	Rows           []Row
	Updates        []UpdateRow
	Table          *TableMapEvent
}

// Row is one row image. NullBitmap has one bit per present column.
type Row struct {
	NullBitmap []byte
	Columns    []ColumnValue
}

// UpdateRow contains the before and after images of an UPDATE row.
type UpdateRow struct {
	Before Row
	After  Row
}

// ColumnValue is a value from a row image. Data excludes any length prefix;
// Raw includes the complete encoded field.
type ColumnValue struct {
	Index int
	Type  byte
	Null  bool
	Data  []byte
	Raw   []byte
}

// QueryEvent is a decoded QUERY_EVENT.
type QueryEvent struct {
	eventBase
	ThreadID      uint32
	ExecutionTime uint32
	ErrorCode     uint16
	StatusVars    []byte
	Database      string
	Query         string
}

// RotateEvent announces the next binlog file.
type RotateEvent struct {
	eventBase
	Position uint64
	NextLog  string
}

// XIDEvent commits a transaction.
type XIDEvent struct {
	eventBase
	XID uint64
}

// IntvarEvent carries LAST_INSERT_ID, INSERT_ID, or a random seed.
type IntvarEvent struct {
	eventBase
	VariableType uint8
	Value        uint64
}
