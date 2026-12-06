package diskbuffer

import "os"

func openDirectory(dir string) (*os.File, error) {
	directory, err := os.Open(dir)
	if err != nil {
		return nil, err
	}
	return directory, nil
}
