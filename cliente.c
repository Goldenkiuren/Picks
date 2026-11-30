#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <time.h>
#include <sys/select.h>
#include <stdbool.h>
#include <pthread.h>
#include <errno.h>
#include "common.h"

//constantes globais
#define BROADCAST_IP "255.255.255.255"
#define MAX_RETRIES 3
#define TIMEOUT_MS 500
#define MSG_BUFFER_SIZE 512
#define IP_BUF_LEN 32

//globais do cliente
//requisição (thread de input -> thread principal)
char req_ip[IP_BUF_LEN];
uint32_t req_valor;
bool req_ready = false;
bool input_done = false;   // a entrada terminou (EOF); protegido por req_mutex
pthread_mutex_t req_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t req_cond = PTHREAD_COND_INITIALIZER;
//resposta (qualquer thread -> thread de output)
char resp_msg[MSG_BUFFER_SIZE];
bool resp_ready = false;
bool program_exit = false; // a thread principal terminou; protegido por resp_mutex
pthread_mutex_t resp_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t resp_cond = PTHREAD_COND_INITIALIZER;

/*
função produtora para a thread de output
ela adquire o mutex de resposta, quando livre copia a mensagem para o buffer global
e sinaliza para a thread de output que tem dados prontos
*/
void send_to_output(const char* msg) {
    pthread_mutex_lock(&resp_mutex);
    while (resp_ready) {
        pthread_cond_wait(&resp_cond, &resp_mutex);
    }
    //produz mensagem
    strncpy(resp_msg, msg, MSG_BUFFER_SIZE - 1);
    resp_msg[MSG_BUFFER_SIZE - 1] = '\0';
    resp_ready = true;
    // broadcast: produtores e o consumidor esperam na mesma variável de condição
    pthread_cond_broadcast(&resp_cond);
    pthread_mutex_unlock(&resp_mutex);
}

/*
obtém a data/hora atual e a formata em uma string "YYYY-MM-DD HH:MM:SS".
*/
void get_current_time_str(char* buffer, size_t buffer_size) {
    time_t now = time(0);
    struct tm t;
    localtime_r(&now, &t);
    strftime(buffer, buffer_size, "%Y-%m-%d %H:%M:%S", &t);
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/*
thread consumidora para a stdout
fica bloqueada aguardando resp_cond
quando há mensagem, imprime 'resp_msg' e sinaliza que o buffer está livre.
só termina depois que a thread principal terminou E todas as mensagens foram impressas.
*/
void* output_thread_func(void* arg) {
    (void)arg;
    pthread_mutex_lock(&resp_mutex);
    while (true) {
        //espera resposta ou fim do programa
        while (!resp_ready && !program_exit) {
            pthread_cond_wait(&resp_cond, &resp_mutex);
        }
        if (resp_ready) {
            printf("%s\n", resp_msg);
            fflush(stdout);
            resp_ready = false;
            pthread_cond_broadcast(&resp_cond);
            continue;
        }
        break; // program_exit e nada pendente
    }
    pthread_mutex_unlock(&resp_mutex);
    return NULL;
}

/*
thread "produtora" para stdin
lê linhas no formato "IP_DESTINO VALOR"; quando a entrada é válida, trava req_mutex, espera o
buffer de requisição ficar livre, preenche 'req_ip' e 'req_valor' e sinaliza a thread principal.
em caso de EOF marca 'input_done'; a thread principal ainda termina as requisições pendentes.
*/
void* input_thread_func(void* arg) {
    (void)arg;
    char line[256];

    while (fgets(line, sizeof(line), stdin) != NULL) {
        char ip_str[IP_BUF_LEN];
        long long valor;
        char extra;
        int n = sscanf(line, "%31s %lld %c", ip_str, &valor, &extra);
        if (n <= 0) continue; // linha vazia
        if (n != 2) {
            send_to_output("Erro: formato esperado: IP_DESTINO VALOR");
            continue;
        }

        struct in_addr temp_addr;
        if (inet_aton(ip_str, &temp_addr) == 0) {
            send_to_output("Erro: IP inválido. Tente novamente.");
            continue;
        }
        if (valor < 0 || valor > (long long)UINT32_MAX) {
            send_to_output("Erro: valor deve ser um inteiro não negativo.");
            continue;
        }

        pthread_mutex_lock(&req_mutex);
        // espera main processar a req anterior
        while (req_ready) {
            pthread_cond_wait(&req_cond, &req_mutex);
        }
        strcpy(req_ip, ip_str);
        req_valor = (uint32_t)valor;
        req_ready = true;
        pthread_cond_broadcast(&req_cond);
        pthread_mutex_unlock(&req_mutex);
    }

    send_to_output("Fim de entrada (Ctrl+D) detectado. Encerrando...");
    pthread_mutex_lock(&req_mutex);
    input_done = true;
    pthread_cond_broadcast(&req_cond);
    pthread_mutex_unlock(&req_mutex);
    return NULL;
}

/*
fase de descoberta: envia DESCOBERTA em broadcast até o líder responder.
retorna o último id_req que o líder já processou deste cliente.
*/
static uint32_t discover_leader(int sockfd, const struct sockaddr_in *broadcast_addr, struct sockaddr_in *server_addr) {
    packet discovery_pkt, response_pkt;
    send_to_output("--- Iniciando descoberta de Servidor (Lider) ---");

    while (true) {
        memset(&discovery_pkt, 0, sizeof(packet));
        discovery_pkt.type = htons(TYPE_DESCOBERTA);
        sendto(sockfd, &discovery_pkt, sizeof(packet), 0, (const struct sockaddr *)broadcast_addr, sizeof(*broadcast_addr));

        // pequeno select para esperar resposta
        struct timeval timeout;
        timeout.tv_sec = 1;
        timeout.tv_usec = 0;
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(sockfd, &readfds);

        int ready = select(sockfd + 1, &readfds, NULL, NULL, &timeout);
        if (ready > 0) {
            socklen_t len = sizeof(*server_addr);
            int n = recvfrom(sockfd, &response_pkt, sizeof(packet), 0, (struct sockaddr *)server_addr, &len);
            if (n == (int)sizeof(packet) && ntohs(response_pkt.type) == TYPE_ACK_DESCOBERTA) {
                return ntohl(response_pkt.seqn);
            }
            // outro pacote (ex.: ACK atrasado do líder anterior): ignora e tenta de novo
        } else if (ready == 0) {
            send_to_output("Tentando localizar servidor...");
        }
    }
}

typedef enum { REQ_DONE, REQ_REDISCOVER } req_result;

/*
envia uma requisição e espera a resposta, com retransmissão.
REQ_DONE: o servidor respondeu (ACK ou erro). REQ_REDISCOVER: o servidor não responde ou não é
mais o líder; a mesma requisição (mesmo id_req) deve ser reenviada ao novo líder.
*/
static req_result send_request(int sockfd, const struct sockaddr_in *server_addr,
                               const char *dest_ip, uint32_t valor, uint32_t seqn) {
    char temp_msg[MSG_BUFFER_SIZE];
    char time_buffer[100];
    char server_str[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &server_addr->sin_addr, server_str, sizeof(server_str));

    packet req_pkt;
    memset(&req_pkt, 0, sizeof(packet));
    req_pkt.type = htons(TYPE_REQ);
    req_pkt.seqn = htonl(seqn);
    req_pkt.value = htonl(valor);
    inet_aton(dest_ip, &req_pkt.dest_addr);

    for (int retries = 0; retries < MAX_RETRIES; retries++) {
        if (retries > 0) {
            snprintf(temp_msg, sizeof(temp_msg), "Reenviando req #%u (tentativa %d/%d)...", seqn, retries + 1, MAX_RETRIES);
        } else {
            snprintf(temp_msg, sizeof(temp_msg), "Enviando req #%u para %s (valor: %u)...", seqn, dest_ip, valor);
        }
        send_to_output(temp_msg);
        sendto(sockfd, &req_pkt, sizeof(packet), 0, (const struct sockaddr *)server_addr, sizeof(*server_addr));

        // espera até o fim do timeout; pacotes irrelevantes (de outro remetente, ACKs
        // atrasados) são descartados sem consumir uma tentativa
        long long deadline = now_ms() + TIMEOUT_MS;
        while (true) {
            long long remaining = deadline - now_ms();
            if (remaining <= 0) {
                send_to_output("Timeout...");
                break;
            }
            struct timeval timeout;
            timeout.tv_sec = remaining / 1000;
            timeout.tv_usec = (remaining % 1000) * 1000;
            fd_set readfds;
            FD_ZERO(&readfds);
            FD_SET(sockfd, &readfds);

            int ready = select(sockfd + 1, &readfds, NULL, NULL, &timeout);
            if (ready < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (ready == 0) {
                send_to_output("Timeout...");
                break;
            }

            packet ack_pkt;
            struct sockaddr_in sender_addr;
            socklen_t sender_len = sizeof(sender_addr);
            int n = recvfrom(sockfd, &ack_pkt, sizeof(packet), 0, (struct sockaddr *)&sender_addr, &sender_len);
            if (n != (int)sizeof(packet) ||
                sender_addr.sin_addr.s_addr != server_addr->sin_addr.s_addr ||
                sender_addr.sin_port != server_addr->sin_port) {
                continue;
            }

            uint16_t type = ntohs(ack_pkt.type);
            uint32_t ack_seqn = ntohl(ack_pkt.seqn);
            if (ack_seqn != seqn) continue; // resposta a uma requisição antiga

            if (type == TYPE_ACK_REQ) {
                uint32_t new_balance = ntohl(ack_pkt.balance);
                const char *note = "";
                if (valor > 0 && ntohl(ack_pkt.value) == 0) {
                    note = (new_balance < valor) ? " (transferencia nao realizada: saldo insuficiente)"
                                                 : " (transferencia nao realizada)";
                }
                get_current_time_str(time_buffer, sizeof(time_buffer));
                snprintf(temp_msg, sizeof(temp_msg), "%s server %s id_req %u dest %s value %u new_balance %u%s",
                         time_buffer, server_str, seqn, dest_ip, valor, new_balance, note);
                send_to_output(temp_msg);
                return REQ_DONE;
            }
            if (type == TYPE_ERROR_REQ) {
                snprintf(temp_msg, sizeof(temp_msg), "Erro no servidor: requisicao #%u recusada (destino %s desconhecido).", seqn, dest_ip);
                send_to_output(temp_msg);
                return REQ_DONE;
            }
            if (type == TYPE_REDISCOVER) {
                snprintf(temp_msg, sizeof(temp_msg), "Servidor %s nao e o lider. Refazendo descoberta...", server_str);
                send_to_output(temp_msg);
                return REQ_REDISCOVER;
            }
        }
    }

    send_to_output("Falha critica: Servidor não responde. Iniciando redescoberta...");
    return REQ_REDISCOVER;
}

int main(int argc, char *argv[]) {

    if (argc != 2) {
        fprintf(stderr, "Use: ./cliente <porta>\n");
        return 1;
    }

    int port = atoi(argv[1]);
    int sockfd;
    struct sockaddr_in server_addr, broadcast_addr;

    // inicializa a thread de output imediatamente para logar tudo
    pthread_t output_tid;
    if (pthread_create(&output_tid, NULL, output_thread_func, NULL) != 0) {
        perror("falha ao criar thread de output");
        exit(EXIT_FAILURE);
    }

    //criando socket UDP
    if ((sockfd = socket(AF_INET, SOCK_DGRAM, 0)) < 0) {
        perror("falha na criação do socket.");
        exit(EXIT_FAILURE);
    }

    // habilita broadcast no socket
    int broadcast_enable = 1;
    if (setsockopt(sockfd, SOL_SOCKET, SO_BROADCAST, &broadcast_enable, sizeof(broadcast_enable)) < 0) {
        perror("falha ao habilitar broadcast");
        close(sockfd);
        exit(EXIT_FAILURE);
    }

    // configura endereco de broadcast
    memset(&broadcast_addr, 0, sizeof(broadcast_addr));
    broadcast_addr.sin_family = AF_INET;
    broadcast_addr.sin_port = htons(port);
    inet_aton(BROADCAST_IP, &broadcast_addr.sin_addr);

    uint32_t seqn_local = 0; // último id_req usado
    pthread_t input_tid;
    bool input_thread_started = false;

    // requisição em andamento: sobrevive a uma troca de líder e é reenviada ao novo líder
    bool has_pending = false;
    char p_ip[IP_BUF_LEN];
    uint32_t p_valor = 0, p_seqn = 0;

    while (true) {
        // FASE DE DESCOBERTA
        uint32_t leader_last_req = discover_leader(sockfd, &broadcast_addr, &server_addr);

        char time_buffer[100];
        char msg_buffer[MSG_BUFFER_SIZE];
        char server_str[INET_ADDRSTRLEN];
        get_current_time_str(time_buffer, sizeof(time_buffer));
        inet_ntop(AF_INET, &server_addr.sin_addr, server_str, sizeof(server_str));
        snprintf(msg_buffer, sizeof(msg_buffer), "%s server_addr %s", time_buffer, server_str);
        send_to_output(msg_buffer);

        // cliente reiniciado: continua a numeração a partir do que o servidor já processou
        if (!has_pending && leader_last_req > seqn_local) {
            seqn_local = leader_last_req;
        }

        if (!input_thread_started) {
            if (pthread_create(&input_tid, NULL, input_thread_func, NULL) != 0) {
                perror("falha ao criar thread de input");
                break;
            }
            input_thread_started = true;
        }

        // FASE DE PROCESSAMENTO
        bool rediscover = false;
        while (!rediscover) {
            if (!has_pending) {
                // espera por uma requisição da thread de input
                pthread_mutex_lock(&req_mutex);
                while (!req_ready && !input_done) {
                    pthread_cond_wait(&req_cond, &req_mutex);
                }
                if (!req_ready) {
                    // entrada terminou e não há mais nada para enviar
                    pthread_mutex_unlock(&req_mutex);
                    goto main_loop_exit;
                }
                strcpy(p_ip, req_ip);
                p_valor = req_valor;
                req_ready = false;
                pthread_cond_broadcast(&req_cond);
                pthread_mutex_unlock(&req_mutex);

                p_seqn = ++seqn_local;
                has_pending = true;
            }

            if (send_request(sockfd, &server_addr, p_ip, p_valor, p_seqn) == REQ_DONE) {
                has_pending = false;
            } else {
                rediscover = true; // volta para a descoberta mantendo a requisição pendente
            }
        }
    }

    main_loop_exit:;

    if (input_thread_started) pthread_join(input_tid, NULL);

    pthread_mutex_lock(&resp_mutex);
    program_exit = true;
    pthread_cond_broadcast(&resp_cond);
    pthread_mutex_unlock(&resp_mutex);
    pthread_join(output_tid, NULL);

    close(sockfd);
    return 0;
}
