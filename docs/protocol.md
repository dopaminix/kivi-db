# **Kivi-DB Protocol Specification**

## **Overview**
Kivi-DB is a distributed key-value store. Clients talk to any node over TCP with a line-based text
protocol: one command per line, one reply line per command. Lines end with `\r\n` (a bare `\n` is
accepted too). Several commands may be sent at once (pipelining); replies come back in order.

On connect, the server sends one line before anything else:
```
Welcome to kivi db\r\n
```
Clients must read it before the first reply.

Command names are case-insensitive (`SET`, `set`); keys and values are case-sensitive.
Blank lines are ignored.

---

## **Limits**
- Key: one word (no spaces), at most 256 bytes. Longer: `Error: Key too long.\r\n`
- Value: the rest of the line (it may contain spaces; leading and trailing spaces are dropped), at most
  4096 bytes. Longer: `Error: Value too long.\r\n`
- Line: at most 8192 bytes. Longer: `Error: Line too long.\r\n`. The line is skipped and the
  connection stays usable.
- Connections: `max_connections` per node. Over the limit the server sends
  `Error: Too many connections.\r\n` instead of the welcome line, then closes.

---

## **Commands and Responses**
Every error reply starts with `Error: `. A wrong number of arguments, or an unknown command, gives
`Error: Invalid command.\r\n`. If the database fails, the reply is `Error: Internal error.\r\n`.

### **SET Command**
Adds a new key. It fails if the key already exists.
- **Syntax:** `set <key> <value>\r\n`
- **Success:** `DONE\r\n`
- **Errors:** `Error: Key <key> already exists.\r\n`

### **GET Command**
- **Syntax:** `get <key>\r\n`
- **Success:** `<value>\r\n`
- **Errors:** `Error: Key not found.\r\n`

(A value that itself starts with `Error: ` can't be told apart from an error by text alone; avoid
such values, or check before you store them.)

### **UPDATE Command**
Changes an existing key. It fails if the key doesn't exist.
- **Syntax:** `update <key> <value>\r\n`
- **Success:** `Updated successfully.\r\n`
- **Errors:** `Error: Key not found.\r\n`

### **DELETE Command**
- **Syntax:** `delete <key>\r\n`
- **Success:** `DELETED <key>\r\n`
- **Errors:** `Error: Key not found.\r\n`

### **EXIT Command**
- **Syntax:** `exit\r\n`
- **Reply:** `Goodbye!\r\n`, then the server closes the connection.

---

## **Replication and consistency**
Every node holds all the data. A write is accepted by the node the client is connected to:
1. The node checks the key (SET: must not exist; UPDATE/DELETE: must exist) against its own copy and
   commits the write to its database with a new **version**. In the same transaction it records the
   write as *pending* for every other node.
2. It sends the write to every other node that is up and waits for each one's `OK` (2 s timeout).
3. It replies to the client.

So `DONE` means the write is durable on this node and will reach every other node. Nodes that were
reachable already have it when the client gets the reply. Nodes that were down, or timed out, get it
from the pending table when they come back. Pending writes are stored in SQLite, so they survive a
restart of either side.

**Conflicts.** Two clients can write the same key on different nodes at the same moment (for example,
both `set` a new key, and both get `DONE`). Every node keeps the write with the higher version, so the
nodes end up with the same value: **last writer wins**. The other write is overwritten without an
error. A version is the time in milliseconds, raised if needed above every version the node has already
seen, plus the node's index as a tie-breaker. So a write made after a node has seen another write
always wins over it. A clock that runs far ahead
on one node gives that node's writes an advantage until the others catch up. Deletes leave a tombstone,
so a late write can't bring back a deleted key unless it is newer than the delete.

**What this is not:** reads are local and can be stale while a write is in flight or a node is behind.
SET/UPDATE's "exists" check only looks at the local copy. There is no quorum, no leader and no
transactions across keys. Tombstones are kept forever.

---

## **Node-to-node commands (internal)**
Peers connect to the same port as clients, read the welcome line and identify themselves:
```
PEER [<cluster_key>]\r\n      ->  OK\r\n   (or Error: Permission denied.\r\n and the connection closes)
```
If `cluster_key` is set in `server.conf`, the key must match. If it isn't set, the connection must
come from the IP of one of the configured nodes. Only after `OK` may the connection send:
```
SYNC_SET <key> <version> <value>\r\n   ->  OK\r\n
SYNC_DELETE <key> <version>\r\n        ->  OK\r\n
```
A replica applies the write only if `<version>` is higher than the version it has. It answers `OK`
either way, so writes can be delivered late, twice or out of order. Replicas never forward what they
apply; every node sends its own writes to every other node. On any other connection these commands
get `Error: Permission denied.\r\n`.

The cluster key travels in clear text. On an untrusted network, put the nodes on a private network
or a VPN.
