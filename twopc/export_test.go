package twopc

// EncodeBranchPrepareForTest exposes the internal branch envelope codec so
// external tests can craft logs with a crash mid branch-prepare (partial
// branch sets).
var EncodeBranchPrepareForTest = encodeBranchPrepare
