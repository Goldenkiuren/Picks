# Picks

Trabalho prático de Sistemas Operacionais II (INF01151 - UFRGS): um serviço distribuído de transferência de valores entre clientes, inspirado no Pix.

## O que é

Clientes descobrem o servidor via broadcast e enviam requisições de transferência (`IP_DESTINO VALOR`). O servidor processa cada requisição em uma thread própria, atualiza os saldos e mantém o histórico de transações, garantindo que o saldo total do sistema permaneça constante.

Para tolerar falhas, o servidor é replicado: um líder atende os clientes e propaga cada operação para réplicas de backup (replicação passiva). Se o líder cair, as réplicas elegem um novo líder com o algoritmo do valentão (bully) e os clientes passam a usá-lo automaticamente, sem perder requisições.

## Tecnologias

- C, com threads POSIX (`pthread`), mutexes e variáveis de condição
- Sockets UDP (unicast e broadcast)
- Make para compilação
- Docker e Docker Compose para simular a rede com 3 servidores e 2 clientes

## Objetivo

Praticar conceitos de sistemas operacionais e sistemas distribuídos: concorrência e sincronização, comunicação entre processos, replicação e eleição de líder.

## Como executar

```sh
docker compose up -d --build
docker exec -it client1 ./cliente 8080
```

No cliente, digite `IP_DESTINO VALOR` (ex.: `172.20.0.21 10`); valor `0` consulta o saldo. Para simular a queda do líder: `docker stop server3`.
