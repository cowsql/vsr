#include "config.h"

#include "kv.h"

#include "kv-wire.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static int usage(const char *problem, const char *argument)
{
    if (problem != NULL) {
        fprintf(stderr, "kv: %s: %s\n", problem, argument);
    }
    fputs("usage: kv serve [--durable] NODE DIRECTORY CLIENT-ADDRESS PEER-1 "
          "PEER-2 PEER-3\n"
          "       kv recover [--durable] NODE DIRECTORY CLIENT-ADDRESS PEER-1 "
          "PEER-2 PEER-3\n"
          "       kv client CLIENT-ADDRESS-1 CLIENT-ADDRESS-2 "
          "CLIENT-ADDRESS-3\n"
          "\n"
          "NODE is 1, 2 or 3, PEER-i the peer address of node i. An address "
          "is A.B.C.D:PORT.\n"
          "DIRECTORY must exist. Use serve with an empty directory for a new "
          "group only.\n"
          "Use recover for an existing member, with its previous log or an "
          "empty directory.\n"
          "Servers use replicated mode unless --durable is given. Use the same "
          "mode for all starts of the group.\n",
          stderr);
    return KV_USAGE;
}

static int serve(char **arguments, int count, enum vsr_start_mode start_mode)
{
    struct kv_server_options options = {.durability = VSR_REPLICATED};

    if (count > 0 && strcmp(arguments[0], "--durable") == 0) {
        options.durability = VSR_DURABLE;
        ++arguments;
        --count;
    }
    if (count != 3 + (int)KV_NODES) {
        return usage(NULL, NULL);
    }
    if (strlen(arguments[0]) != 1 || arguments[0][0] < '1' ||
        arguments[0][0] > '0' + (int)KV_NODES) {
        return usage("not a node", arguments[0]);
    }
    options.node = (uint32_t)(arguments[0][0] - '0');
    options.directory = arguments[1];
    options.start_mode = start_mode;
    if (!kv_read_address(arguments[2], &options.clients)) {
        return usage("not an address", arguments[2]);
    }
    for (uint32_t i = 0; i < KV_NODES; ++i) {
        if (!kv_read_address(arguments[3 + i], &options.peers[i])) {
            return usage("not an address", arguments[3 + i]);
        }
    }
    return kv_serve(&options);
}

static int client(char **arguments, int count)
{
    struct sockaddr_in servers[KV_NODES];

    if (count != (int)KV_NODES) {
        return usage(NULL, NULL);
    }
    for (uint32_t i = 0; i < KV_NODES; ++i) {
        if (!kv_read_address(arguments[i], &servers[i])) {
            return usage("not an address", arguments[i]);
        }
    }
    return kv_client(servers);
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "serve") == 0) {
        return serve(argv + 2, argc - 2, VSR_START_NEW);
    }
    if (argc >= 2 && strcmp(argv[1], "recover") == 0) {
        return serve(argv + 2, argc - 2, VSR_START_RECOVER);
    }
    if (argc >= 2 && strcmp(argv[1], "client") == 0) {
        return client(argv + 2, argc - 2);
    }
    return usage(NULL, NULL);
}
