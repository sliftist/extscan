# extscan

Shows what is using the space on an ext4 partition, in seconds.

`du` and similar tools ask the kernel about every file, one by one. extscan opens the partition itself, read-only, and reads
the ext4 structures directly:

1. The inode tables, in big chunks: the size of every file.
2. The contents of every folder, in the order they are on the disk: the names, and what is in what.
3. Everything is added up in memory.

It took 3 to 4 seconds for a 457 GB drive with 1.4 million files, and 22 to 37 seconds for a 458 GB drive with 1.3 to 2.6
million files, both NVMe. `du` took 80 seconds for the first. The data was partly cached for some of these runs.

## Build

```
make
```

This needs a C compiler and make. The program is one static file, so it can be copied to another x86-64 Linux machine (or
whatever it was built for) and run there without installing anything.

## Use

Find the partition with `df -T` (the type has to be `ext4`), then run it as root:

```
sudo ./extscan /dev/nvme0n1p1 /mnt/data
```

The second argument is where the partition is mounted. It is only used as the name of the top folder.

This prints a tree of everything of 1 GB or more, six levels deep. The summary goes to stderr:

- **deleted but still open**: files that were deleted while a program has them open. The space comes back when it closes them.
- **journal/system**: space ext4 uses for itself.
- **no path found**: files that changed during the scan, or a damaged file system.
- **odd structures skipped**: folders stored in a way extscan does not read. If this is not 0, sizes may be too low.

## Web page

`index.html` shows every machine with its drives and how much is free on each, and lets you click through the folders of a drive.
List the drives once in `data/disks.json`:

```
[
    { "id": "data", "machine": "this machine", "partition": "/dev/nvme0n1p1", "mount": "/mnt/data" },
    { "id": "server", "machine": "server", "partition": "/dev/sda2", "mount": "/", "host": "root@server" }
]
```

`id` is any short name without spaces, `machine` is the title the drive is shown under. A drive with a `host` is on another
machine: it is scanned over ssh, which has to work as root without a password. Nothing is installed there.

Then this one command scans all of them at the same time and updates the page. It needs Python 3 and builds extscan when needed:

```
sudo ./update.py
```

A partition that fails is reported and keeps its old scan, and the others are updated.

To make the data for one partition by hand, add a size in MB as a third argument to extscan, and the file to write to as a
fourth (without one it is printed). Everything at least that big is listed, the rest of each folder is added up in one line.

Serve the page with Node.js 20.11 or newer, as root because the button runs `update.py`, and open http://localhost:8091/:

```
sudo node server.mjs
```

The page is a snapshot and says when it was measured. Its button "Update now" runs `update.py`, at most once every 15 minutes
for everybody together. What it printed is in `data/update.log`.

To reach it from other machines, set `EXTSCAN_HOST` to this machine's address in the local network (`EXTSCAN_PORT` changes the
port). There is no login: everybody who can reach it sees the file names and can press the button, so never open it to the
internet. A visitor can do nothing else: the server only knows the fixed addresses of the page, its data, `/status` and
`/update`, runs one fixed command without a shell, and reads nothing else of a request.

To have it always running, put this in `/etc/systemd/system/extscan.service` and run `systemctl enable --now extscan`:

```
[Unit]
Description=Disk usage page
Wants=network-online.target
After=network-online.target

[Service]
Environment=EXTSCAN_HOST=192.168.1.10
ExecStart=/usr/bin/node /path/to/extscan/server.mjs
Restart=always
RestartSec=5

[Install]
WantedBy=multi-user.target
```

## Limits

- ext4 only, without the `meta_bg` option.
- It needs root, to read the partition.
- It always scans the whole partition, not a single folder.
- A hard-linked file is counted once, under the first name found.
- On a partition that is being written to, the numbers can be slightly off.
- Folders stored inside their inode (the `inline_data` option) and very large folders in the old ext3 layout are not fully
  read. They are counted in "odd structures skipped".
