# MiniCloud File Server

**Author:** Sujan Tuladhar · **Course:** CS 351 – C & the POSIX Environment · **Date:** December 2026

MiniCloud is a small self-hosted cloud-storage system written in C. A multithreaded server runs on an Ubuntu Linux server, and a client connects over TCP from any computer to **upload, download, list, and delete** files.

---

## 1. Files

| File | What it does |
|---|---|
| `server.c` | Multithreaded TCP server (one thread per client, logger thread, signal thread) |
| `client.c` | Command-line client (interactive mode or one command at a time) |
| `common.c` / `common.h` | Shared helpers: `writeAll`, `sendLine`, `recvLine`, `copyBytes`, `isValidFileName` |
| `Makefile` | Builds `cloudserver` and `cloudclient` |

## 2. CS 351 concepts used

| Topic | Where it is in the code |
|---|---|
| **Sockets** | `getaddrinfo`, `socket`, `setsockopt(SO_REUSEADDR)`, `bind`, `listen`, `accept`, `connect`, `inet_ntop`, `shutdown` |
| **Threads** | `pthread_create` (detached thread per client), `pthread_join`, `pthread_mutex_t` protecting shared counters, `pthread_cond_timedwait` for clean shutdown |
| **Pipes** | Client threads write log lines into a `pipe()`; a logger thread reads them with `fdopen`/`fgets`. Each line is under `PIPE_BUF`, so lines never get mixed |
| **File I/O** | `open`, `read`, `write`, `close`, `fstat`, `stat`, `rename` (atomic upload), `unlink`, `mkdir`, `opendir`/`readdir`, `fopen`/`fprintf` |
| **Signals** (extra) | SIGINT/SIGTERM blocked with `pthread_sigmask`, handled by `sigwait()` in a dedicated thread; SIGPIPE ignored |
| **Build tools** | Separate compilation, header file, Makefile, `getopt` options |

## 3. Protocol

| Client sends | Server replies |
|---|---|
| `LIST` | `OK`, then one `name size` line per file, then `END` |
| `UPLOAD <name> <size>` | `READY` → client sends the bytes → `OK Saved ...` |
| `DOWNLOAD <name>` | `OK <size>` followed by the bytes, or `ERR ...` |
| `DELETE <name>` | `OK Deleted ...` or `ERR ...` |
| `STATS` | `OK uptime=... active_clients=... uploads=...` |
| `QUIT` | `OK Goodbye` |

Safety rules: names may only use letters, digits, `.`, `_`, `-` and cannot start with `.` (blocks `../etc/passwd`). Max upload is 100 MB. Max 16 clients at once.

---

## 4. Set up the Linux server (UTM VM on your Mac)

**Step 0 – Check your Mac's chip.** Apple menu → About This Mac.
- "Chip: Apple M…" → use the **ARM64** Ubuntu Server ISO and choose **Virtualize**.
- "Processor: Intel" → use the **amd64** ISO and choose **Virtualize**.

**Step 1 – Download.**
- UTM: https://mac.getutm.app (free)
- Ubuntu Server 26.04.1 LTS: https://ubuntu.com/download/server/arm (Apple Silicon) or https://ubuntu.com/download/server (Intel)

**Step 2 – Create the VM in UTM.** `+` → **Virtualize** → **Linux** → browse to the ISO.
Settings: **4 GB RAM, 2 CPU cores, 20 GB disk**. Leave network as **Shared Network** (default).

**Step 3 – Install Ubuntu Server.** Start the VM → *Try or Install Ubuntu Server*. Defaults are fine. Important screens:
- Profile: name `sujan`, server name `minicloud`, pick a password you'll remember.
- **Check "Install OpenSSH server."** ← needed for remote access.
- After install finishes: shut down, then in UTM clear the CD/DVD drive (remove the ISO) and start again.

**Step 4 – First login (in the UTM window).**
```bash
sudo apt update && sudo apt upgrade -y
sudo apt install -y build-essential
ip -4 addr show | grep inet        # note the 192.168.64.x address
```

**Step 5 – SSH in from your Mac** (open Terminal on the Mac):
```bash
ssh sujan@192.168.64.X             # use the IP from step 4
```
From here on, work in this SSH window instead of the UTM window.

**Step 6 – Firewall.**
```bash
sudo ufw allow OpenSSH
sudo ufw allow 9000/tcp
sudo ufw enable
sudo ufw status
```

**Step 7 – Remote access from anywhere (Tailscale, free Personal plan).**
On the VM:
```bash
curl -fsSL https://tailscale.com/install.sh | sh
sudo tailscale up                  # open the link it prints and sign in
tailscale ip -4                    # note the 100.x.y.z address
```
On your Mac: install Tailscale from https://tailscale.com/download and sign in with the **same account**.
Now `ssh sujan@100.x.y.z` works from any network (home, campus, phone hotspot). You can also install Tailscale + an SSH app (e.g., Termius) on your phone to show access from a second device.

**Step 8 – Copy the project to the server and build** (run on the Mac, in the folder that contains `minicloud/`):
```bash
scp -r minicloud sujan@100.x.y.z:~
ssh sujan@100.x.y.z
cd ~/minicloud && make
```
Expected: compiles with **no warnings or errors**.

**Step 9 – Build the client on the Mac** (for a true remote demo):
```bash
xcode-select --install             # once, if 'make' is missing
cd minicloud && make cloudclient
```

## 5. Run it

On the server (SSH window 1):
```bash
./cloudserver                      # port 9000, storage/ folder, server.log
./cloudserver -p 9000 -d storage -l server.log   # same, explicit
```

On the Mac (Terminal window 2):
```bash
./cloudclient 100.x.y.z 9000                 # interactive
./cloudclient 100.x.y.z 9000 list            # one command
./cloudclient 100.x.y.z 9000 upload photo.jpg
./cloudclient 100.x.y.z 9000 download photo.jpg copy.jpg
```

Interactive commands: `list`, `upload <file> [name]`, `download <name> [file]`, `delete <name>`, `stats`, `help`, `quit`.

Stop the server with **Ctrl+C** → it logs `Server stopped cleanly`.

---

## 6. Demo script for the video (about 12 minutes)

Screen layout: left = SSH window to the server, right = Mac Terminal running the client.

| Time | What to show | What to say |
|---|---|---|
| 0:00–1:30 | Title slide, why you built it | Personal cloud storage; resume project |
| 1:30–3:30 | Architecture + concepts slides | Sockets, threads, pipe logger, file I/O |
| 3:30–4:30 | `ssh sujan@100.x.y.z`, then `hostnamectl`, `ip -4 addr` | "This is the Linux server, accessed remotely" |
| 4:30–5:00 | `make clean && make` | "Builds with zero warnings" |
| 5:00–5:30 | `./cloudserver` | Point at the startup log lines |
| 5:30–8:30 | Client: `list` → `upload` a photo/PDF → `list` → `download` it as `copy.jpg` → `shasum` original vs copy | Watch server log update live |
| 8:30–9:30 | Two clients at once (open a 3rd terminal), run `stats` | Thread-per-client, mutex-protected counters |
| 9:30–10:15 | `download ../../etc/passwd` → `ERR Invalid file name`; `download nope.txt` → `ERR File not found` | Input validation / security |
| 10:15–10:45 | Ctrl+C on server → `Server stopped cleanly`; `cat server.log` | Signal thread + pipe EOF shutdown |
| 10:45–12:00 | Challenges, what you liked, Q&A slide | Reflection |

Integrity check commands for the demo:
```bash
shasum -a 256 photo.jpg copy.jpg     # Mac: hashes must match
```

## 7. Troubleshooting

| Problem | Fix |
|---|---|
| `Connection refused` | Server not running, or wrong port. Check `sudo ufw status` shows 9000/tcp |
| `ssh: connect ... timed out` | VM is off or Mac asleep. Start VM; confirm IP with `ip -4 addr` / `tailscale ip -4` |
| `bind/listen: Address already in use` | Old server still running: `pkill cloudserver`, or use `-p 9001` |
| `make: command not found` (VM) | `sudo apt install -y build-essential` |
| `make: command not found` (Mac) | `xcode-select --install` |
| Upload refused: invalid name | Rename the file using only letters, digits, `.` `_` `-` |
