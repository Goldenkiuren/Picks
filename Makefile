#flags de compilação
CC=gcc
CFLAGS=-pthread -Wall

all: servidor cliente

servidor: servidor.c common.h
	$(CC) $(CFLAGS) servidor.c -o servidor

cliente: cliente.c common.h
	$(CC) $(CFLAGS) cliente.c -o cliente

clean:
	rm -f servidor cliente

.PHONY: all clean
