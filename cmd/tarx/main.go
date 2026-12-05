package main

import (
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"

	"prescreen.local/ps-cfcebbcf8f/tarx"
)

func main() {
	if err := run(os.Args[1:], os.Stdout, os.Stderr); err != nil {
		fmt.Fprintf(os.Stderr, "tarx: %v\n", err)
		os.Exit(1)
	}
}

func run(args []string, stdout, stderr io.Writer) error {
	if len(args) == 0 {
		usage(stderr)
		return nil
	}
	switch args[0] {
	case "-h", "--help", "help":
		usage(stdout)
		return nil
	case "pack":
		return runPack(args[1:])
	case "list":
		return runList(args[1:], stdout)
	case "extract":
		return runExtract(args[1:])
	default:
		usage(stderr)
		return fmt.Errorf("unknown command %q", args[0])
	}
}

func usage(w io.Writer) {
	fmt.Fprintln(w, "Usage:")
	fmt.Fprintln(w, "  tarx pack [-o archive.tar] [-name member-name] [-sparse=true] <file>")
	fmt.Fprintln(w, "  tarx list <archive.tar>")
	fmt.Fprintln(w, "  tarx extract [-o directory] <archive.tar>")
}

func runPack(args []string) error {
	flags := flag.NewFlagSet("pack", flag.ContinueOnError)
	flags.SetOutput(os.Stderr)
	output := flags.String("o", "", "output tar path (default: <file>.tar)")
	memberName := flags.String("name", "", "archive member name (default: base file name)")
	sparse := flags.Bool("sparse", true, "encode regular files as PAX Sparse 1.0")
	if err := flags.Parse(args); err != nil {
		return err
	}
	if flags.NArg() != 1 {
		return fmt.Errorf("pack requires exactly one file path")
	}
	sourcePath := flags.Arg(0)
	name := *memberName
	if name == "" {
		name = filepath.Base(sourcePath)
	}
	archivePath := *output
	if archivePath == "" {
		archivePath = sourcePath + ".tar"
	}
	archiveFile, err := os.Create(archivePath)
	if err != nil {
		return err
	}
	writer := tarx.NewWriter(archiveFile)
	if *sparse {
		err = writer.WriteSparsePath(sourcePath, name)
	} else {
		err = writer.WriteRegularPath(sourcePath, name)
	}
	if err != nil {
		_ = archiveFile.Close()
		return err
	}
	if err := writer.Close(); err != nil {
		_ = archiveFile.Close()
		return err
	}
	if err := archiveFile.Close(); err != nil {
		return err
	}
	fmt.Printf("wrote %s\n", archivePath)
	return nil
}

func runList(args []string, stdout io.Writer) error {
	flags := flag.NewFlagSet("list", flag.ContinueOnError)
	flags.SetOutput(os.Stderr)
	if err := flags.Parse(args); err != nil {
		return err
	}
	if flags.NArg() != 1 {
		return fmt.Errorf("list requires one archive path")
	}
	archiveFile, err := os.Open(flags.Arg(0))
	if err != nil {
		return err
	}
	defer archiveFile.Close()
	reader := tarx.NewReader(archiveFile)
	for {
		entry, err := reader.Next()
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return err
		}
		kind := "file"
		if entry.Header.Typeflag == tarx.TypeDirectory {
			kind = "dir"
		} else if entry.Sparse != nil {
			kind = fmt.Sprintf("sparse segments=%d real=%d", len(entry.Sparse.Segments), entry.Header.Size)
		}
		fmt.Fprintf(stdout, "%s\t%d\t%s\n", kind, entry.Header.Size, entry.Header.Name)
	}
}

func runExtract(args []string) error {
	flags := flag.NewFlagSet("extract", flag.ContinueOnError)
	flags.SetOutput(os.Stderr)
	outputDir := flags.String("o", ".", "extraction root")
	if err := flags.Parse(args); err != nil {
		return err
	}
	if flags.NArg() != 1 {
		return fmt.Errorf("extract requires one archive path")
	}
	archiveFile, err := os.Open(flags.Arg(0))
	if err != nil {
		return err
	}
	defer archiveFile.Close()
	if err := tarx.ExtractArchive(archiveFile, *outputDir); err != nil {
		return err
	}
	fmt.Printf("extracted to %s\n", *outputDir)
	return nil
}
