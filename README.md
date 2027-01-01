# DSA 2026 — Time-Travel Debugger

Project 01 for Data Structures and Algorithms (Phases 01 and 02).

The server takes an existing `source.bin` file containing instructions in the project's C-- language. It checks the program, resolves function calls, executes it, records snapshots, and creates `session.tdbg`.

## Pipeline

1. Pass 0x0: validate `func` and `func_end` declarations.
2. Pass 0x1: create `resolve.bin` and patch CALL destination offsets.
3. Pass 0x2: execute from `main` using a custom linked-list Stack and doubly linked Timeline.
4. Pass 0x3: write the header, snapshots, and dense index to `session.tdbg`.

## Build and run on Ubuntu or another POSIX system

```bash
g++ -std=c++17 -O2 server.cpp -o server
g++ -std=c++17 -O2 -pthread load_balancer.cpp -o load_balancer
g++ -std=c++17 -O2 client.cpp -o client

./server 5001
# In a second terminal:
./load_balancer 127.0.0.1 5001 5000
# In a third terminal:
./client 127.0.0.1 5000
```

At the client prompt, type `start program.trace`, then `next`, `prv`, or `jmp next 3` / `jmp prv 3`. Type `help` for the command list. The load balancer starts `./server 5001` itself when the backend is unavailable, so starting the server manually is optional. All three programs use the current directory for their generated files.

The server also retains its Phase 01 standalone mode: place `source.bin` in its working directory and run `./server`. On success it creates `resolve.bin` and `session.tdbg`.

### Create a sample trace

The client needs a local trace file for `start`. Before launching the client, save this example as `program.trace` in its working directory. It matches the valid input from the [integration test](tests/integration.py).

```text
func foo b
set a 10
add b a
func_end
func main
set k 10
call foo k
func_end
```

Start the client and enter `start program.trace`. Use `next` to step through the call and watch `k` change from 10 to 20. Use `prv` to inspect the preceding snapshot.

## Integration test

```bash
mkdir -p build
g++ -std=c++17 -O2 server.cpp -o build/server
g++ -std=c++17 -O2 -pthread load_balancer.cpp -o build/load_balancer
g++ -std=c++17 -O2 client.cpp -o build/client
python3 tests/integration.py --bin-dir "$(pwd)/build"
```

The test runs all three programs, checks navigation and argument updates, rejects a damaged upload, and confirms that a failed `start` leaves the previous session active.

## Phase 02 protocol

Each network message is `[status: 1 byte][payload][CRC-32: 4 bytes]`. Status 0 carries a trace upload or `.tdbg` response; status 1 carries an error. CRC-32 covers the status and payload, and its four-byte trailer uses network byte order. The sender streams the file and appends the trailer. The receiver retains the final four bytes until EOF and verifies them. The load balancer checks both directions and withholds a bad trailer from the next hop. The client uses the network only for `start`; navigation reads local snapshots through the `.tdbg` dense index.

## `.tdbg` file layout (version 1)

The header has four fields in this order: `TTDB` (4 bytes), `version` (4 bytes), `stepCount` (4 bytes), and `indexOffset` (8 bytes).

After the header, each snapshot stores `stackDepth` (4 bytes), followed by the active frames from top to bottom. Each frame stores the function name, argument count, return line, local count, arguments, and locals. Strings are written as their length (`int32_t`) followed by the characters; each variable includes a name and an `int32_t` value. Only active frames and variables are written, because `std::string` objects cannot safely be written as raw C++ objects.

At `indexOffset`, the file contains `stepCount` consecutive `int64_t` offsets. Entry `i` identifies the start of snapshot `i`. Integer fields use the host machine's native byte order; the current build targets Ubuntu on x86-64.

## Notes

Function arguments are copied into the called frame and copied back to the caller when the function returns. Execution snapshots are stored after executed instructions, including the initial `main` frame. The server handles one request at a time; the load balancer queues up to eight waiting clients.
