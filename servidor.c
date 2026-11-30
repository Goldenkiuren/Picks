#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <time.h>
#include <pthread.h>
#include <stdbool.h>
#include <errno.h>
#include "common.h"

// constantes globais
#define MAX_CLIENTS 100
#define INITIAL_BALANCE SALDO_INICIAL
#define LOG_MSG_LEN 256
#define MAX_REPLICAS 10

// configurações de tempo para eleição
#define HEARTBEAT_INTERVAL_US 500000
#define ELECTION_TIMEOUT_US 1500000
#define WAIT_ANSWER_TIMEOUT_US 2500000

void get_current_time(char* buffer, size_t buffer_size);

// globais do servidor
client_data client_table[MAX_CLIENTS];
int num_clients = 0;
uint32_t num_transactions = 0;
uint32_t total_transferred = 0;
uint32_t total_balance = 0;
int sockfd;

// controle de replicação e eleição
int my_id = 0;
bool is_leader = false;
int current_leader_id = -1;
struct timespec last_heartbeat_time; // protegido por election_mutex

typedef struct {
    int id;
    struct sockaddr_in addr;
    bool active;
} replica_info;

replica_info replicas[MAX_REPLICAS];
int num_replicas = 0;

// mutexes
// ordem de aquisição (para evitar deadlock):
//   client_table_mutex -> client_lock (menor índice primeiro) -> stats_mutex
// as threads de requisição nunca adquirem client_table_mutex enquanto seguram um client_lock.
pthread_mutex_t client_table_mutex;
pthread_mutex_t stats_mutex;
pthread_mutex_t log_mutex;
pthread_cond_t  update_cond;

// mutex para controle de eleição
pthread_mutex_t election_mutex = PTHREAD_MUTEX_INITIALIZER;
bool election_in_progress = false;
bool received_answer = false; // flag para saber se alguém maior respondeu

// sistema de log
typedef struct log_node {
    char text[LOG_MSG_LEN];
    struct log_node *next;
} log_node_t;

static log_node_t *log_head = NULL;
static log_node_t *log_tail = NULL;

static void push_log(const char *txt) {
    log_node_t *n = malloc(sizeof(log_node_t));
    if (!n) {return;}
    strncpy(n->text, txt, LOG_MSG_LEN-1);
    n->text[LOG_MSG_LEN-1] = '\0';
    n->next = NULL;
    pthread_mutex_lock(&log_mutex);
    if (log_tail) { log_tail->next = n; }
    else { log_head = n; }
    log_tail = n;
    pthread_cond_signal(&update_cond);
    pthread_mutex_unlock(&log_mutex);
}

static void *interface_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&log_mutex);
    while (1) {
        while (log_head == NULL) {
            pthread_cond_wait(&update_cond, &log_mutex);
        }
        while (log_head) {
            log_node_t *n = log_head;
            log_head = n->next;
            if (log_head == NULL) log_tail = NULL;
            printf("%s\n", n->text);
            fflush(stdout);
            free(n);
        }
    }
    pthread_mutex_unlock(&log_mutex);
    return NULL;
}

// converte IP para string de forma thread-safe (inet_ntoa usa um buffer estático compartilhado)
static void ip_to_str(struct in_addr addr, char *buf) {
    inet_ntop(AF_INET, &addr, buf, INET_ADDRSTRLEN);
}

// funções auxiliares
int find_client(struct sockaddr_in* cliaddr) {
    for (int i = 0; i < num_clients; i++) {
        if (client_table[i].client_ip.s_addr == cliaddr->sin_addr.s_addr) return i;
    }
    return -1;
}

int find_client_ip(struct in_addr ip_addr) {
    for (int i = 0; i < num_clients ; i++) {
        if (client_table[i].client_ip.s_addr == ip_addr.s_addr) return i;
    }
    return -1;
}

// marca que recebemos sinal de vida do líder
static void touch_heartbeat(void) {
    pthread_mutex_lock(&election_mutex);
    clock_gettime(CLOCK_MONOTONIC, &last_heartbeat_time);
    pthread_mutex_unlock(&election_mutex);
}

// envia uma resposta simples (ACK, erro, redirecionamento) para um cliente
static void send_reply(uint16_t type, uint32_t seqn, uint32_t balance, uint32_t value,
                       const struct sockaddr_in *to, socklen_t len) {
    packet pkt;
    memset(&pkt, 0, sizeof(packet));
    pkt.type = htons(type);
    pkt.seqn = htonl(seqn);
    pkt.balance = htonl(balance);
    pkt.value = htonl(value);
    sendto(sockfd, &pkt, sizeof(packet), 0, (const struct sockaddr *)to, len);
}

// helper para enviar pacote para uma réplica específica
void send_to_replica(int replica_idx, int type) {
    if (replicas[replica_idx].id == my_id) return;
    packet pkt;
    memset(&pkt, 0, sizeof(packet));
    pkt.type = htons(type);
    pkt.seqn = htonl(my_id);
    sendto(sockfd, &pkt, sizeof(packet), 0,
          (struct sockaddr*)&replicas[replica_idx].addr, sizeof(struct sockaddr_in));
}

// broadcast para todas as réplicas
void broadcast_to_replicas(int type) {
    for(int i=0; i < num_replicas; i++) {
        send_to_replica(i, type);
    }
}

// replicação de transação: 'value' é o valor efetivamente aplicado (0 se a transferência foi recusada)
// e 'balance_src' é o saldo absoluto da origem após a operação
void replicate_transaction(struct in_addr src, struct in_addr dest, uint32_t value, uint32_t seqn, uint32_t balance_src) {
    packet rep_pkt;
    memset(&rep_pkt, 0, sizeof(packet));
    rep_pkt.type = htons(TYPE_REPLICATION);
    rep_pkt.src_addr = src;
    rep_pkt.dest_addr = dest;
    rep_pkt.value = htonl(value);
    rep_pkt.seqn = htonl(seqn);
    rep_pkt.balance = htonl(balance_src);

    for(int i=0; i < num_replicas; i++) {
        sendto(sockfd, &rep_pkt, sizeof(packet), 0,
              (struct sockaddr*)&replicas[i].addr, sizeof(struct sockaddr_in));
    }
}

// cria uma entrada na tabela de clientes (chamar com client_table_mutex travado)
static int add_client_entry(struct in_addr ip, int32_t balance) {
    if (num_clients >= MAX_CLIENTS) return -1;
    int idx = num_clients;
    client_table[idx].client_ip = ip;
    client_table[idx].last_req = 0;
    client_table[idx].balance = balance;
    if (pthread_mutex_init(&client_table[idx].client_lock, NULL) != 0) return -1;
    num_clients++;
    return idx;
}

// recalcula o saldo total do banco a partir da tabela (chamar com client_table_mutex travado)
static void recompute_total_balance(void) {
    uint32_t sum = 0;
    for (int k = 0; k < num_clients; k++) {
        pthread_mutex_lock(&client_table[k].client_lock);
        sum += (uint32_t)client_table[k].balance;
        pthread_mutex_unlock(&client_table[k].client_lock);
    }
    pthread_mutex_lock(&stats_mutex);
    total_balance = sum;
    pthread_mutex_unlock(&stats_mutex);
}

// registra um novo cliente (chamar com client_table_mutex travado)
int register_new_client(struct sockaddr_in* cliaddr) {
    int new_client_id = add_client_entry(cliaddr->sin_addr, INITIAL_BALANCE);
    if (new_client_id == -1) return -1;

    pthread_mutex_lock(&stats_mutex);
    total_balance += INITIAL_BALANCE;
    uint32_t local_total_bal = total_balance;
    uint32_t local_num_trans = num_transactions;
    uint32_t local_total_trans = total_transferred;
    pthread_mutex_unlock(&stats_mutex);

    char time_str[100];
    char ip_str[INET_ADDRSTRLEN];
    char logbuf[LOG_MSG_LEN];
    get_current_time(time_str, sizeof(time_str));
    ip_to_str(cliaddr->sin_addr, ip_str);
    snprintf(logbuf, sizeof(logbuf),
             "%s client %s id_req 0 dest 0 value 0 num_transactions %u total_transferred %u total_balance %u",
             time_str, ip_str, local_num_trans, local_total_trans, local_total_bal);
    push_log(logbuf);
    return new_client_id;
}

void get_current_time(char* buffer, size_t buffer_size) {
    time_t now = time(0);
    struct tm t;
    localtime_r(&now, &t);
    strftime(buffer, buffer_size, "%Y-%m-%d %H:%M:%S", &t);
}

// --- TRANSFERÊNCIA DE ESTADO ---
// envia a tabela de clientes e as estatísticas completas para outra réplica.
// usado quando uma réplica (re)entra no grupo, para que ela não assuma a liderança com estado vazio/defasado.
static void send_state_snapshot(const struct sockaddr_in *to) {
    packet pkt;
    int count;

    pthread_mutex_lock(&client_table_mutex);
    count = num_clients;
    for (int i = 0; i < num_clients; i++) {
        memset(&pkt, 0, sizeof(packet));
        pkt.type = htons(TYPE_STATE_CLIENT);
        pthread_mutex_lock(&client_table[i].client_lock);
        pkt.src_addr = client_table[i].client_ip;
        pkt.seqn = htonl(client_table[i].last_req);
        pkt.balance = htonl((uint32_t)client_table[i].balance);
        pthread_mutex_unlock(&client_table[i].client_lock);
        sendto(sockfd, &pkt, sizeof(packet), 0, (const struct sockaddr *)to, sizeof(struct sockaddr_in));
    }
    memset(&pkt, 0, sizeof(packet));
    pkt.type = htons(TYPE_STATE_STATS);
    pthread_mutex_lock(&stats_mutex);
    pkt.seqn = htonl(num_transactions);
    pkt.value = htonl(total_transferred);
    pkt.balance = htonl(total_balance);
    pthread_mutex_unlock(&stats_mutex);
    pthread_mutex_unlock(&client_table_mutex);
    sendto(sockfd, &pkt, sizeof(packet), 0, (const struct sockaddr *)to, sizeof(struct sockaddr_in));

    char ip_str[INET_ADDRSTRLEN];
    char logbuf[LOG_MSG_LEN];
    ip_to_str(to->sin_addr, ip_str);
    snprintf(logbuf, sizeof(logbuf), "--- Estado enviado para %s (%d clientes) ---", ip_str, count);
    push_log(logbuf);
}

// aplica uma entrada de estado recebida (sobrescreve a entrada local)
static void apply_state_client(const packet *pkt) {
    pthread_mutex_lock(&client_table_mutex);
    int idx = find_client_ip(pkt->src_addr);
    if (idx == -1) idx = add_client_entry(pkt->src_addr, INITIAL_BALANCE);
    if (idx != -1) {
        pthread_mutex_lock(&client_table[idx].client_lock);
        client_table[idx].balance = (int32_t)ntohl(pkt->balance);
        client_table[idx].last_req = ntohl(pkt->seqn);
        pthread_mutex_unlock(&client_table[idx].client_lock);
    }
    pthread_mutex_unlock(&client_table_mutex);
}

// aplica as estatísticas recebidas (último pacote do snapshot)
static void apply_state_stats(const packet *pkt) {
    pthread_mutex_lock(&client_table_mutex);
    pthread_mutex_lock(&stats_mutex);
    num_transactions = ntohl(pkt->seqn);
    total_transferred = ntohl(pkt->value);
    pthread_mutex_unlock(&stats_mutex);
    recompute_total_balance();
    int count = num_clients;
    pthread_mutex_unlock(&client_table_mutex);

    pthread_mutex_lock(&stats_mutex);
    uint32_t n = num_transactions, t = total_transferred, b = total_balance;
    pthread_mutex_unlock(&stats_mutex);

    char logbuf[LOG_MSG_LEN];
    snprintf(logbuf, sizeof(logbuf),
             "--- Estado sincronizado: %d clientes num_transactions %u total_transferred %u total_balance %u ---",
             count, n, t, b);
    push_log(logbuf);
}

// --- ELEIÇÃO ---

// assumir liderança
void become_leader() {
    pthread_mutex_lock(&election_mutex);
    is_leader = true;
    current_leader_id = my_id;
    election_in_progress = false;
    pthread_mutex_unlock(&election_mutex);

    char logbuf[LOG_MSG_LEN];
    snprintf(logbuf, sizeof(logbuf), "--- EU SOU O NOVO LIDER (ID %d) ---", my_id);
    push_log(logbuf);

    // avisa liderança
    broadcast_to_replicas(TYPE_COORDINATOR);
}

// deixa de ser líder em favor de 'new_leader'. se éramos o líder, passamos nosso estado
// para o novo líder, que pode ter acabado de reiniciar com a tabela vazia.
static void step_down(int new_leader, const struct sockaddr_in *new_leader_addr) {
    pthread_mutex_lock(&election_mutex);
    bool was_leader = is_leader;
    is_leader = false;
    current_leader_id = new_leader;
    // reinicia o timer: sem isso, um ex-líder detectaria "timeout" do novo líder na hora
    clock_gettime(CLOCK_MONOTONIC, &last_heartbeat_time);
    pthread_mutex_unlock(&election_mutex);

    if (was_leader) {
        char logbuf[LOG_MSG_LEN];
        snprintf(logbuf, sizeof(logbuf), "--- Cedendo a lideranca para o servidor %d ---", new_leader);
        push_log(logbuf);
        send_state_snapshot(new_leader_addr);
    }
}

// inicia o processo de eleição
void start_election() {
    pthread_mutex_lock(&election_mutex);
    election_in_progress = true;
    received_answer = false;
    pthread_mutex_unlock(&election_mutex);

    char logbuf[LOG_MSG_LEN];
    snprintf(logbuf, sizeof(logbuf), "--- INICIANDO ELEICAO (Meu ID: %d) ---", my_id);
    push_log(logbuf);

    bool sent_election = false;
    // 1. envia ELECTION para todos com ID maior
    for(int i=0; i<num_replicas; i++) {
        if (replicas[i].id > my_id) {
            send_to_replica(i, TYPE_ELECTION);
            sent_election = true;
        }
    }

    // 2. se não há ninguém com ID maior, vence imediatamente
    if (!sent_election) {
        become_leader();
        return;
    }

    // 3. espera por respostas
    usleep(WAIT_ANSWER_TIMEOUT_US);

    pthread_mutex_lock(&election_mutex);
    if (!received_answer) {
        // ninguém maior respondeu, ganha
        pthread_mutex_unlock(&election_mutex);
        become_leader();
    } else {
        // alguém maior respondeu, volta a ser backup e espera o COORDINATOR
        election_in_progress = false;
        pthread_mutex_unlock(&election_mutex);
        snprintf(logbuf, sizeof(logbuf), "--- Recebi ANSWER, aguardando novo Lider... ---");
        push_log(logbuf);
    }
}

// wrapper com a assinatura correta para pthread_create
static void *election_thread(void *arg) {
    (void)arg;
    start_election();
    return NULL;
}

// dispara uma eleição em outra thread, se não houver uma em andamento
static void spawn_election_if_idle(void) {
    pthread_mutex_lock(&election_mutex);
    bool should_start = !election_in_progress && !is_leader;
    if (should_start) election_in_progress = true;
    pthread_mutex_unlock(&election_mutex);

    if (should_start) {
        pthread_t elect_tid;
        if (pthread_create(&elect_tid, NULL, election_thread, NULL) == 0) {
            pthread_detach(elect_tid);
        } else {
            pthread_mutex_lock(&election_mutex);
            election_in_progress = false;
            pthread_mutex_unlock(&election_mutex);
        }
    }
}

// thread dedicada ao monitoramento e heartbeat
void* monitor_thread(void* arg) {
    (void)arg;
    touch_heartbeat();

    while(1) {
        if (is_leader) {
            // envio heartbeats periodicamente
            broadcast_to_replicas(TYPE_HEARTBEAT);
            usleep(HEARTBEAT_INTERVAL_US);
        } else {
            // verifica se o líder morreu
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);

            pthread_mutex_lock(&election_mutex);
            long diff_us = (now.tv_sec - last_heartbeat_time.tv_sec) * 1000000L +
                           (now.tv_nsec - last_heartbeat_time.tv_nsec) / 1000;
            bool timed_out = diff_us > ELECTION_TIMEOUT_US && !election_in_progress && !is_leader;
            int leader = current_leader_id;
            if (timed_out) {
                // reseta timer para não spammar
                clock_gettime(CLOCK_MONOTONIC, &last_heartbeat_time);
            }
            pthread_mutex_unlock(&election_mutex);

            if (timed_out) {
                char logbuf[LOG_MSG_LEN];
                snprintf(logbuf, sizeof(logbuf), "--- TIMEOUT DETECTADO DO LIDER %d ---", leader);
                push_log(logbuf);
                start_election();
            }
            usleep(200000); // check a cada 200ms
        }
    }
    return NULL;
}

// --- REPLICAÇÃO PASSIVA (lado do backup) ---
// processada na thread de recepção, na ordem de chegada: se cada pacote fosse tratado
// por uma thread própria, duas atualizações poderiam ser aplicadas fora de ordem e a mais
// antiga seria descartada pelo teste de seqn, perdendo uma transferência.
static void handle_replication(const packet *pkt) {
    if (is_leader) return; // o líder é a fonte do estado

    struct in_addr src_ip = pkt->src_addr;
    struct in_addr dest_ip = pkt->dest_addr;
    uint32_t val = ntohl(pkt->value);
    uint32_t r_seqn = ntohl(pkt->seqn);
    int32_t src_balance = (int32_t)ntohl(pkt->balance);
    bool applied = false;

    // reset heartbeat timer pois recebemos dados válidos do líder
    touch_heartbeat();

    pthread_mutex_lock(&client_table_mutex);

    // sincroniza tabela de clientes
    int src_idx = find_client_ip(src_ip);
    if (src_idx == -1) src_idx = add_client_entry(src_ip, INITIAL_BALANCE);

    // só uma transferência efetivada garante que o destino existe no líder;
    // requisições recusadas (destino desconhecido) não devem criar contas fantasmas
    int dest_idx = -1;
    if (val > 0) {
        dest_idx = find_client_ip(dest_ip);
        if (dest_idx == -1) dest_idx = add_client_entry(dest_ip, INITIAL_BALANCE);
    }

    if (src_idx != -1) {
        pthread_mutex_lock(&client_table[src_idx].client_lock);
        if (r_seqn > client_table[src_idx].last_req) {
            client_table[src_idx].last_req = r_seqn;
            // saldo da origem é absoluto (corrige qualquer divergência); destino recebe o crédito
            client_table[src_idx].balance = src_balance;
            if (val > 0 && dest_idx != -1 && dest_idx != src_idx) {
                pthread_mutex_lock(&client_table[dest_idx].client_lock);
                client_table[dest_idx].balance += (int32_t)val;
                pthread_mutex_unlock(&client_table[dest_idx].client_lock);
            }
            applied = true;
        }
        pthread_mutex_unlock(&client_table[src_idx].client_lock);
    }

    if (applied && val > 0) {
        pthread_mutex_lock(&stats_mutex);
        num_transactions++;
        total_transferred += val;
        pthread_mutex_unlock(&stats_mutex);
    }
    // a tabela pode ter ganho entradas novas mesmo sem transação aplicada (registro)
    recompute_total_balance();
    pthread_mutex_unlock(&client_table_mutex);

    if (applied) {
        pthread_mutex_lock(&stats_mutex);
        uint32_t n = num_transactions, t = total_transferred, b = total_balance;
        pthread_mutex_unlock(&stats_mutex);

        char time_str[100], src_str[INET_ADDRSTRLEN], dest_str[INET_ADDRSTRLEN];
        char logbuf[LOG_MSG_LEN];
        get_current_time(time_str, sizeof(time_str));
        ip_to_str(src_ip, src_str);
        ip_to_str(dest_ip, dest_str);
        snprintf(logbuf, sizeof(logbuf),
                 "[backup] %s client %s id_req %u dest %s value %u num_transactions %u total_transferred %u total_balance %u",
                 time_str, src_str, r_seqn, dest_str, val, n, t, b);
        push_log(logbuf);
    }
}

typedef struct {
    packet pkt;
    struct sockaddr_in client_addr;
    socklen_t len;
} request_data;

// --- REQUISIÇÃO DO CLIENTE (somente no líder) ---
static void handle_client_request(const packet *pkt, const struct sockaddr_in *client_addr, socklen_t len) {
    uint32_t seqn = ntohl(pkt->seqn);
    uint32_t value = ntohl(pkt->value);

    if (!is_leader) {
        // backup não atende clientes: manda o cliente redescobrir o líder (e reenviar a requisição)
        send_reply(TYPE_REDISCOVER, seqn, 0, 0, client_addr, len);
        return;
    }

    pthread_mutex_lock(&client_table_mutex);
    int origin_idx = find_client((struct sockaddr_in *)client_addr);
    int dest_idx = find_client_ip(pkt->dest_addr);
    pthread_mutex_unlock(&client_table_mutex);

    if (origin_idx == -1) {
        // cliente desconhecido por este líder (ex.: registro perdido no failover):
        // a redescoberta registra o cliente e a requisição é reenviada
        send_reply(TYPE_REDISCOVER, seqn, 0, 0, client_addr, len);
        return;
    }

    int lock1 = origin_idx;
    int lock2 = -1;
    if (dest_idx != -1 && dest_idx != origin_idx) {
        if (origin_idx < dest_idx) { lock1 = origin_idx; lock2 = dest_idx; }
        else { lock1 = dest_idx; lock2 = origin_idx; }
    }

    pthread_mutex_lock(&client_table[lock1].client_lock);
    if (lock2 != -1) pthread_mutex_lock(&client_table[lock2].client_lock);

    char logbuf[LOG_MSG_LEN];
    char time_str[100], ip_origin[INET_ADDRSTRLEN], ip_dest[INET_ADDRSTRLEN];
    get_current_time(time_str, sizeof(time_str));
    ip_to_str(client_addr->sin_addr, ip_origin);
    ip_to_str(pkt->dest_addr, ip_dest);

    uint32_t expected_seqn = client_table[origin_idx].last_req + 1;
    uint32_t current_balance = (uint32_t)client_table[origin_idx].balance;
    uint32_t local_num_trans, local_total_trans, local_total_bal;

    // seqn > esperado só ocorre após failover com replicação perdida: o cliente nunca pula
    // números, então a requisição é nova e é processada (não pode ser descartada).
    if (seqn >= expected_seqn) {
        client_table[origin_idx].last_req = seqn;

        if (dest_idx == -1) {
            // erro destino
            snprintf(logbuf, sizeof(logbuf),
                     "%s client %s id_req %u dest %s value %u ERRO destino desconhecido",
                     time_str, ip_origin, seqn, ip_dest, value);
            push_log(logbuf);
            replicate_transaction(client_addr->sin_addr, pkt->dest_addr, 0, seqn, current_balance);
            send_reply(TYPE_ERROR_REQ, seqn, current_balance, 0, client_addr, len);
        } else {
            // transferência (value > 0) ou consulta de saldo (value == 0)
            uint32_t applied = 0;
            if (value > 0 && origin_idx != dest_idx && current_balance >= value) {
                client_table[origin_idx].balance -= (int32_t)value;
                client_table[dest_idx].balance += (int32_t)value;
                applied = value;
            }
            uint32_t new_balance = (uint32_t)client_table[origin_idx].balance;

            pthread_mutex_lock(&stats_mutex);
            if (applied) {
                num_transactions++;
                total_transferred += applied;
            }
            local_num_trans = num_transactions;
            local_total_trans = total_transferred;
            local_total_bal = total_balance;
            pthread_mutex_unlock(&stats_mutex);

            snprintf(logbuf, sizeof(logbuf),
                     "%s client %s id_req %u dest %s value %u num_transactions %u total_transferred %u total_balance %u",
                     time_str, ip_origin, seqn, ip_dest, value,
                     local_num_trans, local_total_trans, local_total_bal);
            push_log(logbuf);

            // replica ANTES de confirmar ao cliente: se o líder cair logo após o ACK,
            // os backups já têm a transação. só o valor efetivamente aplicado é replicado.
            replicate_transaction(client_addr->sin_addr, pkt->dest_addr, applied, seqn, new_balance);
            // ack.value = valor aplicado; 0 em uma transferência indica que ela foi recusada
            send_reply(TYPE_ACK_REQ, seqn, new_balance, applied, client_addr, len);
        }
    } else {
        // DUP: retransmissão de algo já processado -> reenvia ACK da última requisição
        pthread_mutex_lock(&stats_mutex);
        local_num_trans = num_transactions;
        local_total_trans = total_transferred;
        local_total_bal = total_balance;
        pthread_mutex_unlock(&stats_mutex);

        snprintf(logbuf, sizeof(logbuf),
                 "%s client %s DUP!! id_req %u dest %s value %u num_transactions %u total_transferred %u total_balance %u",
                 time_str, ip_origin, seqn, ip_dest, value,
                 local_num_trans, local_total_trans, local_total_bal);
        push_log(logbuf);

        send_reply(TYPE_ACK_REQ, client_table[origin_idx].last_req, current_balance, value, client_addr, len);
    }

    if (lock2 != -1) pthread_mutex_unlock(&client_table[lock2].client_lock);
    pthread_mutex_unlock(&client_table[lock1].client_lock);
}

void* process_request(void* arg) {
    request_data* data = (request_data*)arg;
    packet pkt = data->pkt;
    struct sockaddr_in client_addr = data->client_addr;
    socklen_t len = data->len;
    free(data);

    char logbuf[LOG_MSG_LEN];
    uint16_t type = ntohs(pkt.type);
    uint32_t sender_id = ntohl(pkt.seqn); // nas msgs de controle, seqn carrega o ID

    // --- TRATAMENTO DE MENSAGENS DE CONTROLE  ---

    if (type == TYPE_HEARTBEAT) {
        if (!is_leader) {
            touch_heartbeat();
            pthread_mutex_lock(&election_mutex);
            current_leader_id = (int)sender_id;
            pthread_mutex_unlock(&election_mutex);
        } else if ((int)sender_id > my_id) {
            // dois líderes ao mesmo tempo (ex.: COORDINATOR perdido): o de ID maior prevalece
            step_down((int)sender_id, &client_addr);
        } else if ((int)sender_id < my_id) {
            // um líder de ID menor não soube de mim: reafirma a liderança
            broadcast_to_replicas(TYPE_COORDINATOR);
        }
    }

    else if (type == TYPE_ELECTION) {
        // eleicao
        send_reply(TYPE_ANSWER, my_id, 0, 0, &client_addr, len);

        snprintf(logbuf, sizeof(logbuf), "Recebi ELECTION de %u. Enviei ANSWER.", sender_id);
        push_log(logbuf);

        if (is_leader) {
            // a réplica de ID menor (re)entrou ou perdeu heartbeats: garante que ela tenha o estado atual
            send_state_snapshot(&client_addr);
        } else {
            spawn_election_if_idle();
        }
    }

    else if (type == TYPE_ANSWER) {
        // recebe resposta de alguém maior e desisto.
        pthread_mutex_lock(&election_mutex);
        if (election_in_progress) {
            received_answer = true;
            snprintf(logbuf, sizeof(logbuf), "Recebi ANSWER de %u. Respeitando autoridade.", sender_id);
            push_log(logbuf);
        }
        pthread_mutex_unlock(&election_mutex);
    }

    else if (type == TYPE_COORDINATOR) {
        if ((int)sender_id < my_id) {
            // o novo líder é menor que eu: disputo a liderança
            snprintf(logbuf, sizeof(logbuf), "--- IGNORANDO COORDENADOR %u (SOU MAIOR: %d) E INICIANDO ELEICAO ---", sender_id, my_id);
            push_log(logbuf);
            if (is_leader) broadcast_to_replicas(TYPE_COORDINATOR);
            else spawn_election_if_idle();
        } else {
            pthread_mutex_lock(&election_mutex);
            if (election_in_progress) {
                received_answer = true;
                push_log("Recebi COORDINATOR durante eleição. Abortando minha candidatura.");
            }
            pthread_mutex_unlock(&election_mutex);
            step_down((int)sender_id, &client_addr);
        }
    }
    // --- LÓGICA DE DESCOBERTA (CLIENTE) ---
    else if (type == TYPE_DESCOBERTA) {
        // apenas o LÍDER responde descoberta
        if (is_leader) {
            uint32_t last_req = 0;
            pthread_mutex_lock(&client_table_mutex);
            int client_idx = find_client(&client_addr);
            if (client_idx == -1) {
                client_idx = register_new_client(&client_addr);
                // replica criação do cliente
                if (client_idx != -1) {
                    replicate_transaction(client_addr.sin_addr, client_addr.sin_addr, 0, 0, INITIAL_BALANCE);
                }
            }
            if (client_idx != -1) {
                pthread_mutex_lock(&client_table[client_idx].client_lock);
                last_req = client_table[client_idx].last_req;
                pthread_mutex_unlock(&client_table[client_idx].client_lock);
            }
            pthread_mutex_unlock(&client_table_mutex);

            // o ACK informa o último id_req processado, para que um cliente reiniciado
            // continue a numeração em vez de ter todas as requisições tratadas como DUP
            send_reply(TYPE_ACK_DESCOBERTA, last_req, 0, 0, &client_addr, len);
        }
    }

    // --- REQUISIÇÃO DO CLIENTE ---
    else if (type == TYPE_REQ) {
        handle_client_request(&pkt, &client_addr, len);
    }

    return NULL;
}

int main(int argc, char *argv[]) {
    setbuf(stdout, NULL);
    // uso: ./servidor <porta> <meu_id> <id_replica1> <ip_replica1> <porta_replica1> ...
    if (argc < 3) {
        fprintf(stderr, "Uso: ./servidor <porta> <meu_id> [id_rep ip_rep porta_rep ...]\n");
        return 1;
    }

    int port = atoi(argv[1]);
    my_id = atoi(argv[2]);

    is_leader = false;
    current_leader_id = -1;

    printf("Iniciando Servidor ID %d na porta %d.\n", my_id, port);

    // parse dos argumentos das replicas
    int arg_idx = 3;
    while(arg_idx + 2 < argc && num_replicas < MAX_REPLICAS) {
        int r_id = atoi(argv[arg_idx]);
        char* ip_str = argv[arg_idx+1];
        int r_port = atoi(argv[arg_idx+2]);

        replicas[num_replicas].id = r_id; // Armazena ID
        replicas[num_replicas].active = true;
        replicas[num_replicas].addr.sin_family = AF_INET;
        replicas[num_replicas].addr.sin_port = htons(r_port);
        if (inet_aton(ip_str, &replicas[num_replicas].addr.sin_addr) == 0) {
            fprintf(stderr, "IP de replica invalido: %s\n", ip_str);
            return 1;
        }

        printf("Replica Vizinha: ID %d IP %s Port %d\n", r_id, ip_str, r_port);

        num_replicas++;
        arg_idx += 3;
    }

    struct sockaddr_in server_addr;

    if (pthread_mutex_init(&client_table_mutex, NULL) != 0 ||
            pthread_mutex_init(&stats_mutex, NULL) != 0 ||
            pthread_mutex_init(&log_mutex, NULL) != 0 ||
            pthread_cond_init(&update_cond, NULL) != 0) {
            perror("falha ao inicializar mutexes/cond globais.\n");
            exit(EXIT_FAILURE);
    }

    if ((sockfd = socket(AF_INET, SOCK_DGRAM, 0)) < 0) {
        perror("falha em criar o socket");
        exit(EXIT_FAILURE);
    }

    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(port);

    if (bind(sockfd, (const struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        perror("falha no bind");
        exit(EXIT_FAILURE);
    }

    // mensagem inicial obrigatória da especificação
    char time_str[100];
    get_current_time(time_str, sizeof(time_str));
    printf("%s num_transactions 0 total_transferred 0 total_balance 0\n", time_str);

    pthread_t int_tid;
    if (pthread_create(&int_tid, NULL, interface_thread, NULL) != 0) {
        perror("falha ao criar thread de interface");
        close(sockfd);
        exit(EXIT_FAILURE);
    }
    pthread_detach(int_tid);

    // inicia thread de monitoramento
    pthread_t mon_tid;
    if (pthread_create(&mon_tid, NULL, monitor_thread, NULL) != 0) {
        perror("falha ao criar thread de monitoramento");
        exit(EXIT_FAILURE);
    }
    pthread_detach(mon_tid);

    // dispara eleição inicial
    spawn_election_if_idle();

    while(1) {
        struct sockaddr_in client_addr_temp;
        packet pkt_temp;
        socklen_t len = sizeof(client_addr_temp);

        int n = recvfrom(sockfd, &pkt_temp, sizeof(packet), 0, (struct sockaddr *)&client_addr_temp, &len);
        if (n != (int)sizeof(packet)) continue; // erro ou pacote malformado

        uint16_t type = ntohs(pkt_temp.type);

        // atualizações de estado vindas do líder: aplicadas em ordem, nesta thread
        if (type == TYPE_REPLICATION) { handle_replication(&pkt_temp); continue; }
        if (type == TYPE_STATE_CLIENT) { apply_state_client(&pkt_temp); continue; }
        if (type == TYPE_STATE_STATS)  { apply_state_stats(&pkt_temp); continue; }

        // demais mensagens: uma thread por requisição
        request_data* data = (request_data*)malloc(sizeof(request_data));
        if (data == NULL) { continue; }

        data->pkt = pkt_temp;
        data->client_addr = client_addr_temp;
        data->len = len;

        pthread_t thread_id;
        if (pthread_create(&thread_id, NULL, process_request, (void*)data) != 0) {
            free(data);
            continue;
        }
        pthread_detach(thread_id);
    }

    close(sockfd);
    return 0;
}
