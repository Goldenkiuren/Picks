# Picks

*[Leia em português](README.pt-BR.md)*

[![C](https://img.shields.io/badge/language-C-A8B9CC?logo=c&logoColor=white)](servidor.c)
[![Docker](https://img.shields.io/badge/run-Docker%20Compose-2496ED?logo=docker&logoColor=white)](#getting-started)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue)](LICENSE)

**Picks is a distributed money-transfer service in C, inspired by Brazil's Pix.** Clients find the
server with a UDP broadcast and send transfers to each other. The server handles every request in
a thread of its own and is replicated: a leader serves the clients and copies each operation to
backup servers before confirming it. When the leader goes down, the backups elect a new one with
the bully algorithm, and the clients find it and resend what was pending, without any transfer
being lost or applied twice.

Made for Sistemas Operacionais II (INF01151) at UFRGS in 2025 by Augusto Mattei Grohmann and
[João Gabriel Pereira](https://github.com/jGp34). The two stage reports, in Portuguese, are in
[docs/](docs).

## How it works

```mermaid
sequenceDiagram
    participant C as Client
    participant L as Leader
    participant B as Backups
    C->>L: DESCOBERTA (broadcast)
    L-->>C: ACK_DESCOBERTA (last id_req seen)
    C->>L: REQ id_req 1, send 10 to 172.20.0.21
    L->>B: REPLICATION (source balance, value)
    L-->>C: ACK_REQ (new balance)
    L->>B: HEARTBEAT every 0.5 s
    Note over B: no heartbeat for 1.5 s
    B->>B: ELECTION / ANSWER / COORDINATOR
    C->>B: DESCOBERTA again, then the same REQ
```

- **Accounts.** Each client is an account, identified by its IP address, that starts with a
  balance of 100. A request is `DESTINATION_IP VALUE`, and a value of 0 asks for the balance. A
  transfer to an unknown destination gets an error, and one larger than the balance, or to
  yourself, is refused. Money only moves between accounts, so the total in the system only grows
  when a new client joins.
- **Each request runs once.** The client numbers its requests (`id_req`), and the server keeps the
  last number it processed for each client. A retransmission of an old number is logged as
  `DUP!!` and answered again without being applied. The client sends a request up to 3 times,
  waiting 500 ms for each answer, and then looks for the leader again and sends it the same
  `id_req`.
- **Passive replication.** The leader sends each operation to the backups *before* confirming it
  to the client, so a leader that crashes right after its confirmation has already passed the
  operation on. The message carries the source's new balance as an absolute value, which also
  corrects a backup that missed an earlier update. Backups apply these messages in the order they
  arrive, in the receiving thread, so two updates are never applied out of order.
- **Leader election.** The leader sends a heartbeat every 0.5 s. A backup that hears nothing for
  1.5 s starts a bully election. It sends `ELECTION` to every server with a higher ID, and if none
  answers within 2.5 s, it announces itself with `COORDINATOR`. The highest running ID always
  wins, and if two leaders ever coexist, the lower one steps down.
- **State transfer.** A server that restarts comes back with an empty table. When it joins, the
  current leader sends it the whole client table and the totals, so it never leads with an
  empty or outdated state.
- **Threads.** The server's main thread receives every packet and starts a thread for each
  request and control message. A monitor thread sends heartbeats or watches for them, and an
  interface thread prints the log, which the other threads fill through a queue. The client has
  an input thread that reads requests, an output thread that prints, and the main thread that
  talks to the server, connected as producers and consumers with mutexes and condition
  variables.

All messages share one 24-byte packet ([common.h](common.h)) with a type, a sequence number, the
destination and source addresses, a value and a balance.

| Type | From → to | Purpose |
|---|---|---|
| `DESCOBERTA` / `ACK_DESCOBERTA` | client ↔ leader | find the leader, and continue the request numbering |
| `REQ` / `ACK_REQ` / `ERROR_REQ` | client ↔ leader | a transfer or balance query, and its answer |
| `REDISCOVER` | server → client | not the leader, or doesn't know this client, so the client runs discovery again |
| `REPLICATION` | leader → backups | one operation, applied in order |
| `HEARTBEAT` | leader → backups | the leader is alive |
| `ELECTION` / `ANSWER` / `COORDINATOR` | between servers | the bully election |
| `STATE_CLIENT` / `STATE_STATS` | leader → a joining server | the full state |

## Getting started

### Requirements

- **Docker** with Docker Compose. Everything else is built inside the containers.

### Run

```sh
docker compose up -d --build
docker exec -it client1 ./cliente 8080
```

This starts three servers (IDs 1, 2 and 3, at `172.20.0.10` to `172.20.0.12`) and two clients
(`client1` at `172.20.0.20` and `client2` at `172.20.0.21`) on a private Docker network. Server 3
has the highest ID, so it becomes the leader.

In the client, type a destination and a value, for example `172.20.0.21 10`, or `172.20.0.20 0`
to see your balance. Each client has to connect once before others can send money to it, so open
`client2` in a second terminal the same way. To follow a server's log:

```sh
docker logs -f server3
```

### Take the leader down

```sh
docker stop server3     # server 2 is elected, and the clients move to it
docker start server3    # server 3 rejoins, receives the state and leads again
```

### Load test

[gera-requests.sh](gera-requests.sh) writes a file of requests, with a value of 1 or a random
value from 0 to 100:

```sh
./gera-requests.sh 172.20.0.21 1 10000 requests.txt     # or rand instead of 1
docker exec -i client1 ./cliente 8080 < requests.txt
```

Stopping the leader in the middle of a run shows the failover under load.

### Stop

```sh
docker compose down
```

### Without Docker

`make` builds `servidor` and `cliente` on Linux. The arguments are:

```sh
./servidor <port> <my_id> [<id> <ip> <port> for each other server ...]
./cliente <port>
```

The client finds the leader by broadcasting to `<port>`, so each server needs its own IP address
on the same port, which is what the Docker network provides.

## Project layout

```
servidor.c           the server: requests, replication, election, state transfer, log
cliente.c            the client: discovery, requests with retransmission, input and output threads
common.h             the packet and the message types
Makefile             builds both
Dockerfile           a GCC image that builds the project
docker-compose.yml   three servers and two clients on 172.20.0.0/16
gera-requests.sh     generates request files for load tests
docs/                the two stage reports (Portuguese)
```

## Limitations

- **One account per machine.** Clients are identified by IP address only, so two clients on the
  same machine share an account. The server holds up to 100 clients and 10 other servers.
- **Nothing is saved to disk.** If every server stops, all balances are lost.
- **No security.** Messages are plain UDP, with no authentication or encryption.
- **A fixed group of servers.** Each server gets the list of the others on its command line.
- **Replication isn't confirmed.** The leader doesn't wait for the backups. A backup that misses a
  message is corrected the next time that client sends a request.
- **The program's messages and logs are in Portuguese.**

## License

[MIT](LICENSE) © 2025-2026 Augusto Mattei Grohmann and João Gabriel Pereira.
