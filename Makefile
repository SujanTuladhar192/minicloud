# Makefile for MiniCloud File Server
# Author: Sujan Tuladhar
#
#   make          build cloudserver and cloudclient
#   make clean    remove build output

CC      = gcc
CFLAGS  = -std=c11 -Wall -Wextra -Wpedantic -O2 -g
LDLIBS  = -pthread

all: cloudserver cloudclient

cloudserver: server.o common.o
	$(CC) $(CFLAGS) -o $@ server.o common.o $(LDLIBS)

cloudclient: client.o common.o
	$(CC) $(CFLAGS) -o $@ client.o common.o

server.o: server.c common.h
	$(CC) $(CFLAGS) -pthread -c server.c

client.o: client.c common.h
	$(CC) $(CFLAGS) -c client.c

common.o: common.c common.h
	$(CC) $(CFLAGS) -c common.c

clean:
	rm -f *.o cloudserver cloudclient

.PHONY: all clean
