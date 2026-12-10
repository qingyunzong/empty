//go:build !race

package ouch

// raceEnabled 在普通（无竞态插桩）构建下为 false。
const raceEnabled = false
