package copier

// orderedWriter writes a spinning destination (spec v6.2 5.8). Filled in below.
type orderedWriter struct{}

func (w *orderedWriter) metaLater(f func()) { f() }
