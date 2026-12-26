# Picks

*[Read in English](README.md)*

[![C](https://img.shields.io/badge/linguagem-C-A8B9CC?logo=c&logoColor=white)](servidor.c)
[![Docker](https://img.shields.io/badge/execu%C3%A7%C3%A3o-Docker%20Compose-2496ED?logo=docker&logoColor=white)](#como-começar)
[![Licença: MIT](https://img.shields.io/badge/licen%C3%A7a-MIT-blue)](LICENSE)

**O Picks é um serviço distribuído de transferência de dinheiro em C, inspirado no Pix.** Os
clientes encontram o servidor por broadcast UDP e fazem transferências entre si. O servidor atende
cada requisição numa thread própria e é replicado: um líder atende os clientes e copia cada
operação para servidores de backup antes de confirmá-la. Quando o líder cai, os backups elegem um
novo com o algoritmo do valentão (bully), e os clientes o encontram e reenviam o que estava
pendente, sem que nenhuma transferência se perca ou seja aplicada duas vezes.

Feito para a disciplina de Sistemas Operacionais II (INF01151) da UFRGS em 2025 por Augusto Mattei
Grohmann e [João Gabriel Pereira](https://github.com/jGp34). Os relatórios das duas etapas estão em
[docs/](docs).

## Como funciona

```mermaid
sequenceDiagram
    participant C as Cliente
    participant L as Líder
    participant B as Backups
    C->>L: DESCOBERTA (broadcast)
    L-->>C: ACK_DESCOBERTA (último id_req recebido)
    C->>L: REQ id_req 1, enviar 10 para 172.20.0.21
    L->>B: REPLICATION (saldo da origem, valor)
    L-->>C: ACK_REQ (novo saldo)
    L->>B: HEARTBEAT a cada 0,5 s
    Note over B: 1,5 s sem heartbeat
    B->>B: ELECTION / ANSWER / COORDINATOR
    C->>B: DESCOBERTA de novo, depois a mesma REQ
```

- **Contas.** Cada cliente é uma conta, identificada pelo endereço IP, que começa com saldo 100.
  Uma requisição é `IP_DESTINO VALOR`, e o valor 0 consulta o saldo. Uma transferência para um
  destino desconhecido recebe um erro, e uma maior que o saldo, ou para a própria conta, é
  recusada. O dinheiro só passa de uma conta para outra, então o total do sistema só aumenta
  quando um cliente novo entra.
- **Cada requisição é executada uma vez só.** O cliente numera as requisições (`id_req`), e o
  servidor guarda o último número que processou de cada cliente. Uma retransmissão de um número
  antigo aparece no log como `DUP!!` e é respondida de novo, sem ser aplicada. O cliente envia uma
  requisição até 3 vezes, esperando 500 ms pela resposta de cada uma, e depois procura o líder de
  novo e manda para ele o mesmo `id_req`.
- **Replicação passiva.** O líder manda cada operação para os backups *antes* de confirmá-la ao
  cliente, então um líder que cai logo depois de confirmar já repassou a operação. A mensagem leva
  o novo saldo da origem como valor absoluto, o que também corrige um backup que perdeu uma
  atualização anterior. Os backups aplicam essas mensagens na ordem em que chegam, na própria
  thread de recepção, para que duas atualizações nunca sejam aplicadas fora de ordem.
- **Eleição de líder.** O líder manda um heartbeat a cada 0,5 s. Um backup que fica 1,5 s sem
  notícias começa uma eleição do valentão. Ele manda `ELECTION` para todos os servidores de ID
  maior e, se nenhum responder em 2,5 s, se anuncia com `COORDINATOR`. O maior ID em execução
  sempre vence, e se dois líderes chegarem a existir ao mesmo tempo, o de ID menor sai.
- **Transferência de estado.** Um servidor que reinicia volta com a tabela vazia. Quando ele
  entra no grupo, o líder atual manda para ele a tabela de clientes inteira e os totais, então
  ele nunca assume a liderança com o estado vazio ou desatualizado.
- **Threads.** A thread principal do servidor recebe todos os pacotes e cria uma thread para cada
  requisição e mensagem de controle. Uma thread de monitoramento manda os heartbeats ou fica de
  olho neles, e uma thread de interface imprime o log, que as outras threads preenchem por uma
  fila. O cliente tem uma thread de entrada que lê as requisições, uma thread de saída que
  imprime e a thread principal, que conversa com o servidor, ligadas como produtoras e
  consumidoras com mutexes e variáveis de condição.

Todas as mensagens usam o mesmo pacote de 24 bytes ([common.h](common.h)), com o tipo, um número de
sequência, os endereços de destino e de origem, um valor e um saldo.

| Tipo | De → para | Para que serve |
|---|---|---|
| `DESCOBERTA` / `ACK_DESCOBERTA` | cliente ↔ líder | encontrar o líder e continuar a numeração das requisições |
| `REQ` / `ACK_REQ` / `ERROR_REQ` | cliente ↔ líder | uma transferência ou consulta de saldo, e a resposta |
| `REDISCOVER` | servidor → cliente | não é o líder, ou não conhece esse cliente, então o cliente refaz a descoberta |
| `REPLICATION` | líder → backups | uma operação, aplicada em ordem |
| `HEARTBEAT` | líder → backups | o líder está vivo |
| `ELECTION` / `ANSWER` / `COORDINATOR` | entre servidores | a eleição do valentão |
| `STATE_CLIENT` / `STATE_STATS` | líder → servidor que está entrando | o estado completo |

## Como começar

### Requisitos

- **Docker** com o Docker Compose. Todo o resto é compilado dentro dos containers.

### Rodar

```sh
docker compose up -d --build
docker exec -it client1 ./cliente 8080
```

Isso sobe três servidores (IDs 1, 2 e 3, de `172.20.0.10` a `172.20.0.12`) e dois clientes
(`client1` em `172.20.0.20` e `client2` em `172.20.0.21`) numa rede Docker privada. O servidor 3
tem o maior ID, então vira o líder.

No cliente, digite um destino e um valor, por exemplo `172.20.0.21 10`, ou `172.20.0.20 0` para
ver o seu saldo. Cada cliente precisa se conectar uma vez antes de poder receber dinheiro, então
abra o `client2` num segundo terminal do mesmo jeito. Para acompanhar o log de um servidor:

```sh
docker logs -f server3
```

### Derrubar o líder

```sh
docker stop server3     # o servidor 2 é eleito, e os clientes passam para ele
docker start server3    # o servidor 3 volta, recebe o estado e assume a liderança de novo
```

### Teste de carga

O [gera-requests.sh](gera-requests.sh) gera um arquivo de requisições, com valor 1 ou um valor
aleatório de 0 a 100:

```sh
./gera-requests.sh 172.20.0.21 1 10000 requests.txt     # ou rand no lugar de 1
docker exec -i client1 ./cliente 8080 < requests.txt
```

Derrubar o líder no meio da execução mostra a troca de líder com o sistema sob carga.

### Parar

```sh
docker compose down
```

### Sem Docker

O `make` compila o `servidor` e o `cliente` no Linux. Os argumentos são:

```sh
./servidor <porta> <meu_id> [<id> <ip> <porta> para cada um dos outros servidores ...]
./cliente <porta>
```

O cliente encontra o líder com um broadcast para a `<porta>`, então cada servidor precisa de um IP
próprio na mesma porta, que é o que a rede do Docker oferece.

## Estrutura do projeto

```
servidor.c           o servidor: requisições, replicação, eleição, transferência de estado, log
cliente.c            o cliente: descoberta, requisições com retransmissão, threads de entrada e saída
common.h             o pacote e os tipos de mensagem
Makefile             compila os dois
Dockerfile           uma imagem do GCC que compila o projeto
docker-compose.yml   três servidores e dois clientes em 172.20.0.0/16
gera-requests.sh     gera arquivos de requisições para testes de carga
docs/                os relatórios das duas etapas
```

## Limitações

- **Uma conta por máquina.** Os clientes são identificados só pelo IP, então dois clientes na
  mesma máquina dividem a mesma conta. O servidor aceita até 100 clientes e 10 outros servidores.
- **Nada é salvo em disco.** Se todos os servidores pararem, todos os saldos se perdem.
- **Sem segurança.** As mensagens são UDP puro, sem autenticação nem criptografia.
- **Um grupo fixo de servidores.** Cada servidor recebe a lista dos outros pela linha de comando.
- **A replicação não é confirmada.** O líder não espera os backups. Um backup que perde uma
  mensagem é corrigido na próxima vez que aquele cliente faz uma requisição.

## Licença

[MIT](LICENSE) © 2025-2026 Augusto Mattei Grohmann e João Gabriel Pereira.
