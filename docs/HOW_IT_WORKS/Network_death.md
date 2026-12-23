# The EAFNOSUPPORT kill switch — cause, evidence, fix

Build `00ce2627eafafafe6257fdf5a544879fa2da7424` (client 2.748.1527), Sober 1.8.0,
Flatpak, x86-64, unprivileged.

## Symptom

Modify one byte anywhere in the guest image (even a `0x00` in a 128-byte padding
run) and ~25-35 s later every UDP send in the process fails:

```
sendto failed with code -1 for char 1 and length 161.errno Address family not supported by protocol
```

…thousands of times a minute, until the join times out and the client writes
`Sending disconnect with reason: 277`.

Restoring the byte stops it. Re-applying it at t=45 s restarts it. A 200 ms or
2000 ms window never gets caught, a permanent edit always does.

## It is not RakNet, and it is not the game's code path

The same instant the UDP storm starts, the HTTP layer dies too:

```
[DFLog::HttpTraceError] CURLINFO_OS_ERRNO: 97 Address family not supported by protocol
[DFLog::HttpTraceError] CURLOPT_ERRORBUFFER: Failed to connect to apis.roblox.com
                       port 443 after 0 ms: Error
```

`after 0 ms`, zero retries — `socket()` or `connect()` fails before a packet
exists. libcurl is host code. So this is **process-wide**: from that moment on
every `sockaddr` this process builds carries `sa_family = 3` (AF_AX25) instead
of `AF_INET`.

The bytes are really there; it is not a display artefact:

| path | bytes | result |
|---|---|---|
| healthy | `0200 d43d 80745621` | `r=1160` |
| failing | `0300 d43d 80745621` | `errno 97` |

Same peer (`128.116.86.33:15828`), same length, only the family byte differs.

## Where it is consumed

* `0x42f4a4e` is RakNet's `SocketLayer::SendTo`. It does **not** invent the
  family - it reads it:
  `cmp word ptr [r12], 2` → `alen = 0x10`, else `alen = 0x1c`.
* The log line above is printed from `0x42f4c19` inside that function
  (`[DFLog::NetworkSocketSendError]` @ `0x40078d`, printf variant @ `0x57c94b`).
* The address comes from the transport object:
  `0x2abd0b0` does `sendto(fd=[this+0x38], …, addr=0x27d7050(sock),
  alen=0x27d7070(sock))` when `[sock+0xe0] == 0` (unconnected UDP).
* `sigaction@plt` = `0x6ac02a0`, `sendto@plt` = `0x6ac0350`.

So the corruption happens **upstream of the syscall**, in whatever builds the
`SystemAddress` / `sockaddr_in`. Which write produces `3` is still unnamed; the
instrumentation for that is in the hook (see below).

## The fix (shipped, verified)

`exec/exec_hook.cpp` now interposes `sendto`, `sendmsg` and `connect` and
repairs the family in-process, on a copy:

```c
if (a[0] == 3 && a[1] == 0) {        /* family 3, not AF_INET */
    memcpy(&fix, addr, alen);        /* caller's buffer untouched */
    ((unsigned char*)&fix)[0] = 2;
    addr = (const struct sockaddr*)&fix;
}
```

No root, no BPF, no kernel object. (`tools/netfix` does the same thing from a
kprobe and needs `CAP_BPF`; that is no longer required.)

### Verified

* Control: hook loaded, **zero** text edits, 3+ min in game → 0 `sendto failed`.
* `hook_mode = 8202` (bit 13): the hook writes `0xcc` over a zero in a padding
  run at `guest+0x1948f9` and leaves it. The kill switch fires as usual.
* With the repair: **10,001** family-3 sends repaired, **0** `sendto failed` in
  the client log, **no** `Sending disconnect with reason: 277`, client alive
  past 100 s with the page still modified.
* Hook log shows `FIX sendto n=…` (first 8, then every 5000) with the caller.

That is the whole difference between a 68-second session and a live one.

## Diagnostic hooks left in place

* `ST new site=guest+0x… fam=… alen=… fd=… r=… errno=… bytes=…`
  first sighting of every (return address, family) pair carrying an address.
* `S1 n=… tid=… sockfam=… peerfam=… alen=… ra=… bytes=…` + `S1 bt …`
  first 12 failures, with a guest backtrace (only when the repair is disabled).
* `ST bad=N` heartbeat every 2000 failures.
* `FIX <call> n=… ra=… guest+0x… tid=…` repairs.

To let a failure through and capture the caller, gate the repair on a scratch
file (e.g. `repair_off`) and run with `hook_mode = 8202`.

## Correction to `tools/netfix/README.md`

That note says the family is corrupted "after a game has been connected for a
few minutes" and that it is Sober issue #794, independent of the executor. The
control run above (hook loaded, clean image, 3+ minutes) had zero failures, and
editing a single padding byte reproduces the storm deterministically. Both
statements can be true only if #794 is a different, slower path; the
content-correlated one is the one that costs sessions here.

## bind() needs the same repair

`sendto`, `sendmsg` and `connect` were interposed; `bind` was not. The player
client rebuilds its UDP endpoint after a place load and calls

```
bind(sock, inaddr_any:0)   ->  errno 97 (EAFNOSUPPORT)
```

with the same corrupted `sa_family = 3`. The join then aborts with
`Failed to start network client CreatePlayer` and the session dies with reason
278 before it can reconnect — a client that has loaded any chunk could not
rejoin. `bind` is now interposed with the same `repair_family()` and listed in
`exec_hook.map`, so every new socket binds as AF_INET.

## What this means for the executor

Any resident text edit — the capability bypass, for instance — used to be
self-defeating: the edit triggers the kill switch and the session dies in ~68 s.
With the family repaired the edit is free, and `gate_mode = 2` (resident) runs a
full session with `Players.LocalPlayer`, `Players:GetPlayers()` and
`Workspace.CurrentCamera` resolving.
