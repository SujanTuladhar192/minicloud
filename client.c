/*
 * File:    client.c
 * Author:  Sujan Tuladhar
 * Date:    December 2026
 * Purpose: Command-line client for the MiniCloud File Server. Connects to
 *          the server over TCP and lets the user list, upload, download,
 *          and delete files, either interactively or with one command.
 *
 * CS 351 concepts used:
 *   Sockets  - getaddrinfo, socket, connect
 *   File I/O - open, read, write, fstat, rename, unlink
 *
 * Usage:   ./cloudclient <host> [port]                  (interactive)
 *          ./cloudclient <host> <port> <command> [args] (one command)
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "common.h"

#define PROMPT       "minicloud> "
#define INPUT_LEN    512
#define MAX_TOKENS   4
#define PATH_LEN     1024

enum CommandResult
{
    RESULT_OK   = 0,      /* command finished, connection still good */
    RESULT_QUIT = 1,      /* user asked to quit                      */
    RESULT_LOST = -1      /* connection to server broke              */
};

/*
 * Function:      connectToServer
 * Purpose:       Resolve host and port and open a TCP connection.
 * Preconditions: host and port are NUL-terminated strings.
 * Postconditions: Returns a connected socket, or -1 on failure.
 */
static int connectToServer(const char *host, const char *port)
{
    struct addrinfo  hints;
    struct addrinfo *results;
    struct addrinfo *current;
    int              socketFd = -1;
    int              status;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    status = getaddrinfo(host, port, &hints, &results);
    if (status != 0)
    {
        fprintf(stderr, "Cannot resolve %s: %s\n", host, gai_strerror(status));
        return -1;
    }

    for (current = results; current != NULL; current = current->ai_next)
    {
        socketFd = socket(current->ai_family, current->ai_socktype,
                          current->ai_protocol);
        if (socketFd < 0)
        {
            continue;
        }
        if (connect(socketFd, current->ai_addr, current->ai_addrlen) == 0)
        {
            break;
        }
        close(socketFd);
        socketFd = -1;
    }
    freeaddrinfo(results);

    if (socketFd < 0)
    {
        fprintf(stderr, "Cannot connect to %s:%s\n", host, port);
    }
    return socketFd;
}

/*
 * Function:      secondsSince
 * Purpose:       Measure elapsed time for transfer reports.
 * Preconditions: start was filled by clock_gettime(CLOCK_MONOTONIC).
 * Postconditions: Returns seconds elapsed as a double.
 */
static double secondsSince(const struct timespec *start)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)(now.tv_sec - start->tv_sec) +
           (double)(now.tv_nsec - start->tv_nsec) / 1e9;
}

/*
 * Function:      baseName
 * Purpose:       Return the part of a path after the last '/'.
 * Preconditions: path is a NUL-terminated string.
 * Postconditions: Returns a pointer inside path.
 */
static const char *baseName(const char *path)
{
    const char *slash = strrchr(path, '/');

    return (slash != NULL) ? slash + 1 : path;
}

/*
 * Function:      printReply
 * Purpose:       Read one reply line from the server and print it.
 * Preconditions: socketFd is connected.
 * Postconditions: Returns RESULT_OK, or RESULT_LOST if nothing arrived.
 */
static int printReply(int socketFd)
{
    char line[LINE_MAX_LEN];

    if (recvLine(socketFd, line, sizeof(line)) < 0)
    {
        return RESULT_LOST;
    }
    printf("%s\n", line);
    return RESULT_OK;
}

/*
 * Function:      doList
 * Purpose:       Ask the server for its file list and print it as a table.
 * Preconditions: socketFd is connected.
 * Postconditions: Returns RESULT_OK or RESULT_LOST.
 */
static int doList(int socketFd)
{
    char      line[LINE_MAX_LEN];
    char      name[NAME_MAX_LEN];
    long long size;
    int       count = 0;

    if (sendLine(socketFd, "LIST") < 0 ||
        recvLine(socketFd, line, sizeof(line)) < 0)
    {
        return RESULT_LOST;
    }
    if (strcmp(line, "OK") != 0)
    {
        printf("%s\n", line);
        return RESULT_OK;
    }

    printf("%-32s %14s\n", "FILE NAME", "SIZE (bytes)");
    printf("%-32s %14s\n", "--------------------------------",
           "--------------");
    while (1)
    {
        if (recvLine(socketFd, line, sizeof(line)) < 0)
        {
            return RESULT_LOST;
        }
        if (strcmp(line, "END") == 0)
        {
            break;
        }
        if (sscanf(line, "%127s %lld", name, &size) == 2)
        {
            printf("%-32s %14lld\n", name, size);
            count++;
        }
    }
    printf("%d file(s) on server\n", count);
    return RESULT_OK;
}

/*
 * Function:      doUpload
 * Purpose:       Send a local file to the server.
 * Preconditions: socketFd is connected; localPath may be NULL.
 * Postconditions: Returns RESULT_OK or RESULT_LOST.
 */
static int doUpload(int socketFd, const char *localPath, const char *remoteName)
{
    char            line[LINE_MAX_LEN];
    struct stat     fileInfo;
    struct timespec start;
    double          elapsed;
    int             fileFd;

    if (localPath == NULL)
    {
        printf("Usage: upload <local_file> [remote_name]\n");
        return RESULT_OK;
    }
    if (remoteName == NULL)
    {
        remoteName = baseName(localPath);
    }
    if (!isValidFileName(remoteName))
    {
        printf("Invalid remote name '%s' (use letters, digits, . _ -)\n",
               remoteName);
        return RESULT_OK;
    }

    fileFd = open(localPath, O_RDONLY);
    if (fileFd < 0)
    {
        printf("Cannot open %s: %s\n", localPath, strerror(errno));
        return RESULT_OK;
    }
    if (fstat(fileFd, &fileInfo) < 0 || !S_ISREG(fileInfo.st_mode))
    {
        printf("%s is not a regular file\n", localPath);
        close(fileFd);
        return RESULT_OK;
    }

    clock_gettime(CLOCK_MONOTONIC, &start);
    if (sendLine(socketFd, "UPLOAD %s %lld", remoteName,
                 (long long)fileInfo.st_size) < 0 ||
        recvLine(socketFd, line, sizeof(line)) < 0)
    {
        close(fileFd);
        return RESULT_LOST;
    }
    if (strcmp(line, "READY") != 0)          /* server refused */
    {
        printf("%s\n", line);
        close(fileFd);
        return RESULT_OK;
    }

    if (copyBytes(fileFd, socketFd, (long long)fileInfo.st_size) < 0)
    {
        close(fileFd);
        return RESULT_LOST;
    }
    close(fileFd);

    if (recvLine(socketFd, line, sizeof(line)) < 0)
    {
        return RESULT_LOST;
    }
    elapsed = secondsSince(&start);
    printf("%s  [%.3f s]\n", line, elapsed);
    return RESULT_OK;
}

/*
 * Function:      doDownload
 * Purpose:       Fetch a file from the server. Data is written to
 *                "<local>.part" and renamed only when complete, so a
 *                failed download never destroys an existing local file.
 * Preconditions: socketFd is connected; remoteName may be NULL.
 * Postconditions: Returns RESULT_OK or RESULT_LOST.
 */
static int doDownload(int socketFd, const char *remoteName,
                      const char *localPath)
{
    char            line[LINE_MAX_LEN];
    char            tempPath[PATH_LEN];
    struct timespec start;
    long long       size;
    int             fileFd;

    if (remoteName == NULL)
    {
        printf("Usage: download <remote_name> [local_file]\n");
        return RESULT_OK;
    }
    if (localPath == NULL)
    {
        localPath = remoteName;
    }
    snprintf(tempPath, sizeof(tempPath), "%s.part", localPath);

    clock_gettime(CLOCK_MONOTONIC, &start);
    if (sendLine(socketFd, "DOWNLOAD %s", remoteName) < 0 ||
        recvLine(socketFd, line, sizeof(line)) < 0)
    {
        return RESULT_LOST;
    }
    if (strncmp(line, "OK ", 3) != 0)
    {
        printf("%s\n", line);
        return RESULT_OK;
    }
    size = strtoll(line + 3, NULL, 10);

    fileFd = open(tempPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fileFd < 0)
    {
        /* We must still read the bytes the server is sending. */
        printf("Cannot create %s: %s\n", tempPath, strerror(errno));
        fileFd = open("/dev/null", O_WRONLY);
        if (fileFd < 0 || copyBytes(socketFd, fileFd, size) < 0)
        {
            return RESULT_LOST;
        }
        close(fileFd);
        return RESULT_OK;
    }

    if (copyBytes(socketFd, fileFd, size) < 0)
    {
        close(fileFd);
        unlink(tempPath);
        return RESULT_LOST;
    }
    close(fileFd);
    if (rename(tempPath, localPath) < 0)
    {
        printf("Could not save %s: %s\n", localPath, strerror(errno));
        unlink(tempPath);
        return RESULT_OK;
    }

    printf("Downloaded %s -> %s (%lld bytes)  [%.3f s]\n",
           remoteName, localPath, size, secondsSince(&start));
    return RESULT_OK;
}

/*
 * Function:      printHelp
 * Purpose:       List the commands the client understands.
 * Preconditions: None.
 * Postconditions: Help text is printed.
 */
static void printHelp(void)
{
    printf("Commands:\n"
           "  list                                show files on the server\n"
           "  upload <local_file> [remote_name]   send a file to the server\n"
           "  download <remote_name> [local_file] get a file from the server\n"
           "  delete <remote_name>                remove a file on the server\n"
           "  stats                               show server statistics\n"
           "  help                                show this help\n"
           "  quit                                disconnect\n");
}

/*
 * Function:      runCommand
 * Purpose:       Carry out one user command.
 * Preconditions: tokens[0..count-1] hold the command and its arguments.
 * Postconditions: Returns RESULT_OK, RESULT_QUIT, or RESULT_LOST.
 */
static int runCommand(int socketFd, int count, char *tokens[])
{
    const char *command = tokens[0];
    const char *arg1    = (count > 1) ? tokens[1] : NULL;
    const char *arg2    = (count > 2) ? tokens[2] : NULL;

    if (strcasecmp(command, "list") == 0)
    {
        return doList(socketFd);
    }
    if (strcasecmp(command, "upload") == 0)
    {
        return doUpload(socketFd, arg1, arg2);
    }
    if (strcasecmp(command, "download") == 0)
    {
        return doDownload(socketFd, arg1, arg2);
    }
    if (strcasecmp(command, "delete") == 0)
    {
        if (arg1 == NULL)
        {
            printf("Usage: delete <remote_name>\n");
            return RESULT_OK;
        }
        if (sendLine(socketFd, "DELETE %s", arg1) < 0)
        {
            return RESULT_LOST;
        }
        return printReply(socketFd);
    }
    if (strcasecmp(command, "stats") == 0)
    {
        if (sendLine(socketFd, "STATS") < 0)
        {
            return RESULT_LOST;
        }
        return printReply(socketFd);
    }
    if (strcasecmp(command, "help") == 0)
    {
        printHelp();
        return RESULT_OK;
    }
    if (strcasecmp(command, "quit") == 0 || strcasecmp(command, "exit") == 0)
    {
        if (sendLine(socketFd, "QUIT") < 0)
        {
            return RESULT_LOST;
        }
        (void)printReply(socketFd);
        return RESULT_QUIT;
    }

    printf("Unknown command '%s'. Type 'help'.\n", command);
    return RESULT_OK;
}

/*
 * Function:      interactiveLoop
 * Purpose:       Read commands from the keyboard until quit or EOF.
 * Preconditions: socketFd is connected.
 * Postconditions: Returns RESULT_QUIT or RESULT_LOST.
 */
static int interactiveLoop(int socketFd)
{
    char  input[INPUT_LEN];
    char *tokens[MAX_TOKENS];
    char *token;
    int   count;
    int   result;

    printHelp();
    while (1)
    {
        printf(PROMPT);
        fflush(stdout);
        if (fgets(input, sizeof(input), stdin) == NULL)   /* Ctrl+D */
        {
            char quitWord[] = "quit";
            char *quitTokens[1];

            printf("\n");
            quitTokens[0] = quitWord;
            return runCommand(socketFd, 1, quitTokens);
        }

        count = 0;
        token = strtok(input, " \t\r\n");
        while (token != NULL && count < MAX_TOKENS)
        {
            tokens[count++] = token;
            token = strtok(NULL, " \t\r\n");
        }
        if (count == 0)
        {
            continue;
        }

        result = runCommand(socketFd, count, tokens);
        if (result != RESULT_OK)
        {
            return result;
        }
    }
}

/*
 * Function:      main
 * Purpose:       Connect to the server and run commands.
 * Preconditions: argv[1] is the server host name or IP address.
 * Postconditions: Returns EXIT_SUCCESS unless the connection failed.
 */
int main(int argc, char *argv[])
{
    struct sigaction ignoreAction;
    const char      *host;
    const char      *port;
    char             welcome[LINE_MAX_LEN];
    int              socketFd;
    int              result;

    if (argc < 2)
    {
        fprintf(stderr,
                "Usage: %s <host> [port]                   (interactive)\n"
                "       %s <host> <port> <command> [args]  (one command)\n",
                argv[0], argv[0]);
        return EXIT_FAILURE;
    }
    host = argv[1];
    port = (argc >= 3) ? argv[2] : DEFAULT_PORT;

    /* A closed socket should give an error, not kill the client. */
    memset(&ignoreAction, 0, sizeof(ignoreAction));
    ignoreAction.sa_handler = SIG_IGN;
    sigemptyset(&ignoreAction.sa_mask);
    sigaction(SIGPIPE, &ignoreAction, NULL);

    socketFd = connectToServer(host, port);
    if (socketFd < 0)
    {
        return EXIT_FAILURE;
    }
    if (recvLine(socketFd, welcome, sizeof(welcome)) < 0)
    {
        fprintf(stderr, "Server closed the connection\n");
        close(socketFd);
        return EXIT_FAILURE;
    }
    printf("%s\n", welcome);
    if (strncmp(welcome, "OK", 2) != 0)
    {
        close(socketFd);
        return EXIT_FAILURE;
    }

    if (argc > 3)                                   /* one-command mode */
    {
        result = runCommand(socketFd, argc - 3, &argv[3]);
        if (result == RESULT_OK)
        {
            (void)sendLine(socketFd, "QUIT");
            (void)recvLine(socketFd, welcome, sizeof(welcome));
        }
    }
    else
    {
        result = interactiveLoop(socketFd);
    }

    close(socketFd);
    if (result == RESULT_LOST)
    {
        fprintf(stderr, "Connection to server lost\n");
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
