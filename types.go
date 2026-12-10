package binlog

// MySQL column type identifiers used by table-map and rows events.
const (
	MYSQL_TYPE_DECIMAL     byte = 0
	MYSQL_TYPE_TINY        byte = 1
	MYSQL_TYPE_SHORT       byte = 2
	MYSQL_TYPE_LONG        byte = 3
	MYSQL_TYPE_FLOAT       byte = 4
	MYSQL_TYPE_DOUBLE      byte = 5
	MYSQL_TYPE_NULL        byte = 6
	MYSQL_TYPE_TIMESTAMP   byte = 7
	MYSQL_TYPE_LONGLONG    byte = 8
	MYSQL_TYPE_INT24       byte = 9
	MYSQL_TYPE_DATE        byte = 10
	MYSQL_TYPE_TIME        byte = 11
	MYSQL_TYPE_DATETIME    byte = 12
	MYSQL_TYPE_YEAR        byte = 13
	MYSQL_TYPE_NEWDATE     byte = 14
	MYSQL_TYPE_VARCHAR     byte = 15
	MYSQL_TYPE_BIT         byte = 16
	MYSQL_TYPE_TIMESTAMP2  byte = 17
	MYSQL_TYPE_DATETIME2   byte = 18
	MYSQL_TYPE_TIME2       byte = 19
	MYSQL_TYPE_TYPED_ARRAY byte = 20
	MYSQL_TYPE_VECTOR      byte = 242
	MYSQL_TYPE_INVALID     byte = 243
	MYSQL_TYPE_BOOL        byte = 244
	MYSQL_TYPE_JSON        byte = 245
	MYSQL_TYPE_NEWDECIMAL  byte = 246
	MYSQL_TYPE_ENUM        byte = 247
	MYSQL_TYPE_SET         byte = 248
	MYSQL_TYPE_TINY_BLOB   byte = 249
	MYSQL_TYPE_MEDIUM_BLOB byte = 250
	MYSQL_TYPE_LONG_BLOB   byte = 251
	MYSQL_TYPE_BLOB        byte = 252
	MYSQL_TYPE_VAR_STRING  byte = 253
	MYSQL_TYPE_STRING      byte = 254
	MYSQL_TYPE_GEOMETRY    byte = 255
)

// columnMetadataSize is the number of table-map metadata bytes for each
// column type. A negative value marks a type that cannot be decoded safely.
var columnMetadataSize = func() [256]int8 {
	var n [256]int8
	for i := range n {
		n[i] = -1
	}
	for _, t := range []byte{
		MYSQL_TYPE_TINY, MYSQL_TYPE_SHORT, MYSQL_TYPE_LONG,
		MYSQL_TYPE_NULL, MYSQL_TYPE_TIMESTAMP, MYSQL_TYPE_LONGLONG,
		MYSQL_TYPE_INT24, MYSQL_TYPE_DATE, MYSQL_TYPE_TIME, MYSQL_TYPE_DATETIME,
		MYSQL_TYPE_YEAR, MYSQL_TYPE_NEWDATE,
	} {
		n[t] = 0
	}
	for _, t := range []byte{
		MYSQL_TYPE_FLOAT, MYSQL_TYPE_DOUBLE,
		MYSQL_TYPE_TIMESTAMP2, MYSQL_TYPE_DATETIME2, MYSQL_TYPE_TIME2,
		MYSQL_TYPE_TINY_BLOB, MYSQL_TYPE_MEDIUM_BLOB, MYSQL_TYPE_LONG_BLOB,
		MYSQL_TYPE_BLOB, MYSQL_TYPE_JSON, MYSQL_TYPE_GEOMETRY,
		MYSQL_TYPE_VECTOR,
	} {
		n[t] = 1
	}
	for _, t := range []byte{
		MYSQL_TYPE_VARCHAR, MYSQL_TYPE_BIT, MYSQL_TYPE_NEWDECIMAL,
		MYSQL_TYPE_ENUM, MYSQL_TYPE_SET, MYSQL_TYPE_VAR_STRING,
		MYSQL_TYPE_STRING, MYSQL_TYPE_DECIMAL,
	} {
		n[t] = 2
	}
	return n
}()
