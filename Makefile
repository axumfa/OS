CFLAGS = -Wall -pthread

all: server worker client

server: src/server.c src/jobs.c src/sched.c src/proto.c
	gcc $(CFLAGS) -o server src/server.c src/jobs.c src/sched.c src/proto.c

worker: src/worker.c src/proto.c
	gcc $(CFLAGS) -o worker src/worker.c src/proto.c

client: src/client.c src/proto.c
	gcc $(CFLAGS) -o client src/client.c src/proto.c

clean:
	rm -f server worker client
