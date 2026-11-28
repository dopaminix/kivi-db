# **Kivi-DB**  

**Kivi-DB** is a lightweight distributed key-value store developed as part of **CS744: Design and Engineering of Computing Systems**. It supports basic CRUD operations via a simple RESP-like text-based protocol.

---

## **Features**  
- **Distributed Design:** every node holds all the data and accepts reads and writes. Writes are replicated to the other nodes before the client gets its reply.
- **Survives node failures:** a node that was down receives the writes it missed when it comes back. Concurrent writes to the same key converge to the same value on every node (last writer wins).
- **CRUD Operations:**  
  - Set, get, update, and delete key-value pairs.  
- **Lightweight Protocol:** Easy-to-use text-based command system.  
- **Storage:** SQLite (one file per node).

---

## **Requirements**  
- A C compiler and `make`, and the SQLite library with its headers:
```
sudo apt install build-essential libsqlite3-dev
```
- Python 3 for the tests (standard library only). The load-test notebook also needs `pip install -r tests/requirements.txt`.

---

## **Supported Commands**  
1. **SET**: Add a new key-value pair.  
   - Example: `set key value \r\n`  
2. **GET**: Retrieve the value for a given key.  
   - Example: `get key \r\n`  
3. **UPDATE**: Modify the value of an existing key.  
   - Example: `update key value \r\n`  
4. **DELETE**: Remove a key-value pair.  
   - Example: `delete key \r\n`  
5. **EXIT**: Close the connection.

Refer to [protocol.md](./docs/protocol.md) for detailed responses, limits, error handling and the consistency model.

---

## **How to Run**  
1. **Clone the repository:**  
   ```
   git clone https://github.com/dopaminix/kivi-db.git
   cd kivi-db
   ```
2. **Build the project:**  
   ```
   make
   ```
3. **Configure the cluster** in `server.conf` (every node lists every node; see the comments in the file):
   ```
   port=8010
   max_connections=100
   nodes=10.129.131.148,10.129.131.158,10.129.131.198
   ```
4. **Start the server** on each node:  
   ```
   ./bin/server                # reads ./server.conf
   ./bin/server path/to/node.conf
   ```
   `Ctrl-C` (SIGINT) or SIGTERM shuts it down cleanly.
5. **Connect a client** using any TCP client like `telnet` or write your own. 
    ```
    telnet 127.0.0.1 8010
    ```

### Three nodes on one machine
Give each node its own port, its own directory (for `kivi.db`), and tell it which entry it is:
```
# node1/server.conf                         (node2, node3: same, with self=...:8012 / :8013)
nodes=127.0.0.1:8011,127.0.0.1:8012,127.0.0.1:8013
self=127.0.0.1:8011
```
```
(cd node1 && ../bin/server) & (cd node2 && ../bin/server) & (cd node3 && ../bin/server) &
```

---

## **Tests**
```
make test         # builds, then starts real nodes on localhost and checks them over TCP
make test-asan    # the same against an AddressSanitizer + UBSan build
make test-tsan    # the same against a ThreadSanitizer build
```
The tests cover byte-exact replies, pipelined and split commands, size limits, peer authentication,
replication, concurrent writes converging, a node crashing and catching up, and clean shutdown.

`tests/simulate_load.py` is the load test (`python3 tests/simulate_load.py --host 127.0.0.1 --users 50`);
`tests/separate.ipynb` and `tests/segregate.py` summarise its CSV output.

---

## **Project Details**  
**Course:** CS744 - Design and Engineering of Computing Systems  
**Instructor:** Prof. Purushottam Kulkarni  
**Authors:** Mohammad Aasim, Aditya Upadhye

---
