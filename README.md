# SsdFileRefresh

SsdFileRefresh is a small Windows console tool for finding files that are slow to read from storage and safely rewriting selected files.

The tool has three modes:

- `scan`: recursively reads regular files under a root path and writes slow-file entries to a list.
- `pass2`: reads an existing slow-file list, checks those files again, writes remaining slow entries to a `.tmp` list, then renames it back to the original list.
- `rewrite`: reads a slow-file list, copies each file to a temporary file, verifies SHA-256 hashes, preserves timestamps and attributes, then replaces the original file.

During long operations, the console shows an in-place progress line:

```text
processed-file progress count
```

## Requirements

- Windows
- Visual Studio 2022
- MSVC toolset v143
- C++20

## Build

Open `SsdFileRefresh.sln` in Visual Studio and build the desired configuration, or build from a Developer PowerShell:

```powershell
msbuild .\SsdFileRefresh.sln /p:Configuration=Release /p:Platform=x64 /m
```

The release executable is generated under:

```text
x64\Release\SsdFileRefresh.exe
```

## Usage

Scan a root directory and write slow-file results:

```powershell
SsdFileRefresh.exe scan D:\ slow_files.txt
```

Rewrite files listed in a slow-file list:

```powershell
SsdFileRefresh.exe rewrite slow_files.txt
```

Run a second pass after scanning, filtering out entries that are no longer slow:

```powershell
SsdFileRefresh.exe pass2 slow_files.txt
```

## Output

At startup, the tool prints the task it is about to run:

```text
TASK scan root=... outputList=...
TASK pass2 listFile=... tmpList=...
TASK rewrite listFile=...
```

Scan results include records such as:

```text
OPEN_SLOW|ms=...|offset=...|size=...|path
READ_SLOW|ms=...|offset=...|size=...|path
SMALL_FILE_SLOW|ms=...|offset=...|size=...|path
```

Completion summaries:

```text
SCAN_DONE checkedFileCount=... slowFileCount=...
PASS2_DONE checkedFileCount=... slowFileCount=... skip=...
REWRITE_DONE ok=... fail=... skip=...
```

## Safety Notes

`rewrite` modifies files in place after creating a temporary copy and verifying SHA-256 hashes. Use it only on data that has a backup or can be restored.

The generated `slow_files.txt`, build outputs, Visual Studio user settings, and temporary rewrite files are intentionally excluded from git.
