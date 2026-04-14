# memfs — In-Memory Filesystem (FUSE)

Implement file system operations using fuse. The goal of this assignment is to implement a filesystem using **fuse**. Fuse allows one to create their own file system without editing kernel code. On successful completion of this exercise you will have a good understanding of filesystem data structures and how filesystem operations are mapped onto these data structures.

---

## Build

```bash
make all
```

## Run Tests

```bash
make check
```

Or run individual tests:

```bash
python3 ./tests/test_mount.py
```

---

## Usage

```bash
./memfs [mount point]
```

---

## Deliverables

1. A mountable filesystem with the correct file type (directory)
2. The ability to create flat files and directories in the root of the filesystem
3. The ability to create hierarchical files and directories
4. The ability to write data to and read data from files
5. The ability to append data to an existing file
6. The ability to create symlinks to files
7. The filesystem needs to return correct filesizes after write operations
8. The ability to restore its previous data after a crash
9. The ability to query file system statistics

---

## Constraints

- Maximum filename length: **255 ASCII characters**
- Support for **arbitrary file sizes**

---

## Implemented FUSE Operations

| Operation | Description |
|-----------|-------------|
| `getattr` | Returns file metadata (mode, size, timestamps) |
| `readdir` | Lists directory contents |
| `open` | Opens a regular file |
| `read` | Reads data from a file |
| `write` | Writes data to a file |
| `create` | Creates a new regular file |
| `mknod` | Creates a new filesystem node |
| `mkdir` | Creates a new directory |
| `readlink` | Reads the target of a symbolic link |
| `symlink` | Creates a symbolic link |
| `statfs` | Returns filesystem statistics |

---

## Filesystem Statistics (`statfs`)

| Field | Description |
|-------|-------------|
| `f_files` | Number of files in the filesystem |
| `f_namemax` | Maximum filename length (255) |
| `f_blocks` | Memory used for file data (not entire filesystem) |
