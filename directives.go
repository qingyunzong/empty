package strategicmerge

const (
	directivePatch                     = "$patch"
	patchOperationDelete               = "delete"
	patchOperationReplace              = "replace"
	directiveSetElementOrderPrefix     = "$setElementOrder/"
	directiveDeleteFromPrimitivePrefix = "$deleteFromPrimitiveList/"
)

func setElementOrderDirective(field string) string {
	return directiveSetElementOrderPrefix + field
}

func deleteFromPrimitiveDirective(field string) string {
	return directiveDeleteFromPrimitivePrefix + field
}
