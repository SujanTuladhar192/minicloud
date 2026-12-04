/*
 * File:    server.c
 * Author:  Sujan Tuladhar
 * Date:    December 2026
 * Purpose: MiniCloud File Server. A multithreaded TCP server that runs on
 *          a Linux machine and lets remote clients upload, download,
 *          list, and delete files in a storage directory.
 *
 * CS 351 concepts used:
 *   Sockets  - getaddrinfo, socket, setsockopt, bind, listen, accept,
 *              inet_ntop, shutdown
 *   Threads  - pthread_create (one detached thread per client),
 *              pthread_join, a mutex + condition variable protecting
 *              shared state, and a signal thread that uses sigwait
 *   Pipes    - client threads send log lines through a pipe to a logger
 *              thread; each write is smaller than PIPE_BUF, so lines from
 *              different threads never get mixed together
 *   File I/O - open, read, write, close, fstat, stat, rename, unlink,
 *              mkdir, opendir/readdir, fdopen/fgets, fopen/fprintf
 *
 * Usage:   ./cloudserver [-p port] [-d storage_dir] [-l log_file]
 */

#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "common.h"

#define MAX_CLIENTS        16       /* clients served at the same time   */
#define LISTEN_BACKLOG     8        /* pending connections queue length  */
#define STORAGE_LEN        256      /* longest storage directory path */
#define PATH_LEN           1024
#define LOG_MSG_LEN        256      /* < PIPE_BUF, so pipe writes are atomic */
#define SHUTDOWN_WAIT_SEC  5
#define DEFAULT_STORAGE    "storage"
#define DEFAULT_LOGFILE    "server.log"

/* State shared by every thread. All counters are protected by lock. */
typedef struct
{
    char            storageDir[STORAGE_LEN];
    int             listenFd;
    int             logWriteFd;               /* write end of log pipe */
    int             running;
    int             clientFds[MAX_CLIENTS];   /* -1 means slot is free  */
    int             activeClients;
    long            totalConnections;
    long            uploads;
    long            downloads;
    long            deletes;
    time_t          startTime;
    pthread_mutex_t lock;
    pthread_cond_t  allClientsGone;
} ServerState;

/* One of these is handed to each client thread. */
typedef struct
{
    ServerState *state;
    int          clientFd;
    int          slot;
    long         clientId;
    char         address[INET_ADDRSTRLEN];
} ClientInfo;

typedef struct
{
    int   readFd;                             /* read end of log pipe  */
    FILE *logFile;
} LoggerArgs;

typedef struct
{
    ServerState *state;
    sigset_t     signals;
} SignalArgs;

/* ------------------------------------------------------------------ */
/*  Logging (pipe + logger thread)                                     */
/* ------------------------------------------------------------------ */

/*
 * Function:      logMessage
 * Purpose:       Format a log line and write it into the log pipe.
 * Preconditions: state->logWriteFd is the open write end of the pipe.
 * Postconditions: One complete line is written to the pipe in a single
 *                 write(), so it cannot be interleaved with other threads.
 */
static void logMessage(ServerState *state, const char *format, ...)
{
    char    message[LOG_MSG_LEN];
    va_list args;
    int     length;

    va_start(args, format);
    length = vsnprintf(message, sizeof(message) - 1, format, args);
    va_end(args);

    if (length < 0)
    {
        return;
    }
    if (length > (int)sizeof(message) - 2)
    {
        length = (int)sizeof(message) - 2;
    }
    message[length] = '\n';
    (void)writeAll(state->logWriteFd, message, (size_t)length + 1);
}

/*
 * Function:      loggerThread
 * Purpose:       Read lines from the log pipe, add a timestamp, and write
 *                them to the log file and the terminal.
 * Preconditions: arg points to a LoggerArgs with an open pipe read end
 *                and an open log file.
 * Postconditions: Runs until every write end of the pipe is closed
 *                 (fgets returns NULL at end of file), then returns.
 */
static void *loggerThread(void *arg)
{
    LoggerArgs *args = arg;
    FILE       *pipeIn;
    char        line[LOG_MSG_LEN + 1];
    char        stamp[32];
    time_t      now;
    struct tm   local;

    pipeIn = fdopen(args->readFd, "r");
    if (pipeIn == NULL)
    {
        perror("fdopen");
        return NULL;
    }

    while (fgets(line, sizeof(line), pipeIn) != NULL)
    {
        now = time(NULL);
        localtime_r(&now, &local);
        strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local);

        fprintf(args->logFile, "[%s] %s", stamp, line);
        fflush(args->logFile);
        printf("[%s] %s", stamp, line);
        fflush(stdout);
    }

    fclose(pipeIn);
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  Shared state helpers (mutex + condition variable)                  */
/* ------------------------------------------------------------------ */

/*
 * Function:      initState
 * Purpose:       Set every field of the shared server state.
 * Preconditions: storageDir is a NUL-terminated path.
 * Postconditions: state is ready to use; mutex and condition variable
 *                 are initialized.
 */
static void initState(ServerState *state, const char *storageDir)
{
    int i;

    memset(state, 0, sizeof(*state));
    snprintf(state->storageDir, sizeof(state->storageDir), "%s", storageDir);
    state->listenFd   = -1;
    state->logWriteFd = -1;
    state->running    = 1;
    state->startTime  = time(NULL);
    for (i = 0; i < MAX_CLIENTS; i++)
    {
        state->clientFds[i] = -1;
    }
    pthread_mutex_init(&state->lock, NULL);
    pthread_cond_init(&state->allClientsGone, NULL);
}

/*
 * Function:      isRunning
 * Purpose:       Thread-safe read of the running flag.
 * Preconditions: state is initialized.
 * Postconditions: Returns 1 while the server should keep accepting.
 */
static int isRunning(ServerState *state)
{
    int value;

    pthread_mutex_lock(&state->lock);
    value = state->running;
    pthread_mutex_unlock(&state->lock);
    return value;
}

/*
 * Function:      registerClient
 * Purpose:       Reserve a client slot for a new connection.
 * Preconditions: clientFd is a connected socket.
 * Postconditions: Returns the slot number and sets *clientId, or returns
 *                 -1 if the server is full or shutting down.
 */
static int registerClient(ServerState *state, int clientFd, long *clientId)
{
    int slot = -1;
    int i;

    pthread_mutex_lock(&state->lock);
    if (state->running && state->activeClients < MAX_CLIENTS)
    {
        for (i = 0; i < MAX_CLIENTS && slot < 0; i++)
        {
            if (state->clientFds[i] < 0)
            {
                slot = i;
            }
        }
        state->clientFds[slot] = clientFd;
        state->activeClients++;
        state->totalConnections++;
        *clientId = state->totalConnections;
    }
    pthread_mutex_unlock(&state->lock);
    return slot;
}

/*
 * Function:      unregisterClient
 * Purpose:       Free a client slot, close its socket, and wake the main
 *                thread if it is waiting for clients during shutdown.
 * Preconditions: slot was returned by registerClient.
 * Postconditions: The socket is closed and activeClients is decremented.
 */
static void unregisterClient(ServerState *state, int slot)
{
    pthread_mutex_lock(&state->lock);
    close(state->clientFds[slot]);
    state->clientFds[slot] = -1;
    state->activeClients--;
    pthread_cond_broadcast(&state->allClientsGone);
    pthread_mutex_unlock(&state->lock);
}

/*
 * Function:      addToCounter
 * Purpose:       Thread-safe increment of a statistics counter.
 * Preconditions: counter points into state.
 * Postconditions: *counter is one larger.
 */
static void addToCounter(ServerState *state, long *counter)
{
    pthread_mutex_lock(&state->lock);
    (*counter)++;
    pthread_mutex_unlock(&state->lock);
}

/*
 * Function:      buildPath
 * Purpose:       Join the storage directory and a file name.
 * Preconditions: name has already passed isValidFileName.
 * Postconditions: out holds "storageDir/name".
 */
static void buildPath(const ServerState *state, const char *name,
                      char *out, size_t outSize)
{
    snprintf(out, outSize, "%s/%s", state->storageDir, name);
}

/* ------------------------------------------------------------------ */
/*  Command handlers. Each returns 0 if the connection is still good,  */
/*  or -1 if the connection broke and the client thread should end.    */
/* ------------------------------------------------------------------ */

/*
 * Function:      handleList
 * Purpose:       Send the name and size of every stored file.
 * Preconditions: info describes a connected client.
 * Postconditions: Sends "OK", one "name size" line per file, then "END".
 */
static int handleList(ClientInfo *info)
{
    ServerState   *state = info->state;
    DIR           *dir;
    struct dirent *entry;
    struct stat    fileInfo;
    char           path[PATH_LEN];
    int            count = 0;

    dir = opendir(state->storageDir);
    if (dir == NULL)
    {
        return sendLine(info->clientFd, "ERR Cannot open storage directory");
    }
    if (sendLine(info->clientFd, "OK") < 0)
    {
        closedir(dir);
        return -1;
    }

    while ((entry = readdir(dir)) != NULL)
    {
        if (!isValidFileName(entry->d_name))   /* skips ".", "..", temp files */
        {
            continue;
        }
        buildPath(state, entry->d_name, path, sizeof(path));
        if (stat(path, &fileInfo) == 0 && S_ISREG(fileInfo.st_mode))
        {
            if (sendLine(info->clientFd, "%s %lld", entry->d_name,
                         (long long)fileInfo.st_size) < 0)
            {
                closedir(dir);
                return -1;
            }
            count++;
        }
    }
    closedir(dir);

    logMessage(state, "Client #%ld listed %d file(s)", info->clientId, count);
    return sendLine(info->clientFd, "END");
}

/*
 * Function:      handleUpload
 * Purpose:       Receive a file from the client. Data goes into a temp
 *                file first, then rename() swaps it in atomically, so
 *                other clients never see a half-written file.
 * Preconditions: name and sizeText come from "UPLOAD <name> <size>".
 * Postconditions: On success the file is stored and "OK" is sent.
 */
static int handleUpload(ClientInfo *info, const char *name,
                        const char *sizeText)
{
    ServerState *state = info->state;
    char         tempPath[PATH_LEN];
    char         finalPath[PATH_LEN];
    char        *end;
    long long    size;
    int          fileFd;

    if (name == NULL || sizeText == NULL)
    {
        return sendLine(info->clientFd, "ERR Usage: UPLOAD <name> <size>");
    }
    if (!isValidFileName(name))
    {
        logMessage(state, "Client #%ld sent unsafe file name '%s' (rejected)",
                   info->clientId, name);
        return sendLine(info->clientFd,
                        "ERR Invalid file name (use letters, digits, . _ -)");
    }

    errno = 0;
    size  = strtoll(sizeText, &end, 10);
    if (errno != 0 || *end != '\0' || size < 0 || size > MAX_FILE_SIZE)
    {
        return sendLine(info->clientFd, "ERR Invalid size (max %lld bytes)",
                        MAX_FILE_SIZE);
    }

    snprintf(tempPath, sizeof(tempPath), "%s/.upload-%ld.tmp",
             state->storageDir, info->clientId);
    buildPath(state, name, finalPath, sizeof(finalPath));

    fileFd = open(tempPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fileFd < 0)
    {
        return sendLine(info->clientFd, "ERR Cannot create file on server");
    }
    if (sendLine(info->clientFd, "READY") < 0)
    {
        close(fileFd);
        unlink(tempPath);
        return -1;
    }

    if (copyBytes(info->clientFd, fileFd, size) < 0)
    {
        close(fileFd);
        unlink(tempPath);
        logMessage(state, "Client #%ld upload of %s failed mid-transfer",
                   info->clientId, name);
        return -1;
    }
    if (close(fileFd) < 0 || rename(tempPath, finalPath) < 0)
    {
        unlink(tempPath);
        return sendLine(info->clientFd, "ERR Could not save file");
    }

    addToCounter(state, &state->uploads);
    logMessage(state, "Client #%ld uploaded %s (%lld bytes)",
               info->clientId, name, size);
    return sendLine(info->clientFd, "OK Saved %s (%lld bytes)", name, size);
}

/*
 * Function:      handleDownload
 * Purpose:       Send a stored file to the client.
 * Preconditions: name comes from "DOWNLOAD <name>".
 * Postconditions: Sends "OK <size>" followed by the file bytes, or "ERR".
 */
static int handleDownload(ClientInfo *info, const char *name)
{
    ServerState *state = info->state;
    char         path[PATH_LEN];
    struct stat  fileInfo;
    int          fileFd;
    int          result;

    if (name == NULL)
    {
        return sendLine(info->clientFd, "ERR Usage: DOWNLOAD <name>");
    }
    if (!isValidFileName(name))
    {
        logMessage(state, "Client #%ld sent unsafe file name '%s' (rejected)",
                   info->clientId, name);
        return sendLine(info->clientFd, "ERR Invalid file name");
    }

    buildPath(state, name, path, sizeof(path));
    fileFd = open(path, O_RDONLY);
    if (fileFd < 0)
    {
        return sendLine(info->clientFd, "ERR File not found: %s", name);
    }
    if (fstat(fileFd, &fileInfo) < 0 || !S_ISREG(fileInfo.st_mode))
    {
        close(fileFd);
        return sendLine(info->clientFd, "ERR Not a regular file: %s", name);
    }

    if (sendLine(info->clientFd, "OK %lld", (long long)fileInfo.st_size) < 0)
    {
        close(fileFd);
        return -1;
    }
    result = copyBytes(fileFd, info->clientFd, (long long)fileInfo.st_size);
    close(fileFd);

    if (result < 0)
    {
        logMessage(state, "Client #%ld download of %s failed mid-transfer",
                   info->clientId, name);
        return -1;
    }
    addToCounter(state, &state->downloads);
    logMessage(state, "Client #%ld downloaded %s (%lld bytes)",
               info->clientId, name, (long long)fileInfo.st_size);
    return 0;
}

/*
 * Function:      handleDelete
 * Purpose:       Remove a stored file.
 * Preconditions: name comes from "DELETE <name>".
 * Postconditions: The file is removed and "OK" is sent, or "ERR".
 */
static int handleDelete(ClientInfo *info, const char *name)
{
    ServerState *state = info->state;
    char         path[PATH_LEN];

    if (name == NULL)
    {
        return sendLine(info->clientFd, "ERR Usage: DELETE <name>");
    }
    if (!isValidFileName(name))
    {
        return sendLine(info->clientFd, "ERR Invalid file name");
    }

    buildPath(state, name, path, sizeof(path));
    if (unlink(path) < 0)
    {
        return sendLine(info->clientFd, "ERR File not found: %s", name);
    }

    addToCounter(state, &state->deletes);
    logMessage(state, "Client #%ld deleted %s", info->clientId, name);
    return sendLine(info->clientFd, "OK Deleted %s", name);
}

/*
 * Function:      handleStats
 * Purpose:       Report server statistics. Values are copied while the
 *                mutex is held so the report is consistent.
 * Preconditions: info describes a connected client.
 * Postconditions: Sends one "OK ..." line with the statistics.
 */
static int handleStats(ClientInfo *info)
{
    ServerState *state = info->state;
    long         uptime;
    int          active;
    long         connections;
    long         uploads;
    long         downloads;
    long         deletes;

    pthread_mutex_lock(&state->lock);
    uptime      = (long)(time(NULL) - state->startTime);
    active      = state->activeClients;
    connections = state->totalConnections;
    uploads     = state->uploads;
    downloads   = state->downloads;
    deletes     = state->deletes;
    pthread_mutex_unlock(&state->lock);

    return sendLine(info->clientFd,
                    "OK uptime=%lds active_clients=%d total_connections=%ld "
                    "uploads=%ld downloads=%ld deletes=%ld",
                    uptime, active, connections, uploads, downloads, deletes);
}

/* ------------------------------------------------------------------ */
/*  Threads                                                            */
/* ------------------------------------------------------------------ */

/*
 * Function:      clientThread
 * Purpose:       Serve one client: read commands until QUIT or disconnect.
 * Preconditions: arg is a heap-allocated ClientInfo for a registered client.
 * Postconditions: The client's slot is released and arg is freed.
 */
static void *clientThread(void *arg)
{
    ClientInfo  *info  = arg;
    ServerState *state = info->state;
    char         line[LINE_MAX_LEN];
    char        *command;
    char        *arg1;
    char        *arg2;
    char        *savePtr;
    int          keepGoing = 1;

    logMessage(state, "Client #%ld connected from %s",
               info->clientId, info->address);
    if (sendLine(info->clientFd, "OK Welcome to MiniCloud, you are client #%ld",
                 info->clientId) < 0)
    {
        keepGoing = 0;
    }

    while (keepGoing && recvLine(info->clientFd, line, sizeof(line)) >= 0)
    {
        command = strtok_r(line, " ", &savePtr);
        if (command == NULL)
        {
            continue;
        }
        arg1 = strtok_r(NULL, " ", &savePtr);
        arg2 = strtok_r(NULL, " ", &savePtr);

        if (strcmp(command, "LIST") == 0)
        {
            keepGoing = (handleList(info) == 0);
        }
        else if (strcmp(command, "UPLOAD") == 0)
        {
            keepGoing = (handleUpload(info, arg1, arg2) == 0);
        }
        else if (strcmp(command, "DOWNLOAD") == 0)
        {
            keepGoing = (handleDownload(info, arg1) == 0);
        }
        else if (strcmp(command, "DELETE") == 0)
        {
            keepGoing = (handleDelete(info, arg1) == 0);
        }
        else if (strcmp(command, "STATS") == 0)
        {
            keepGoing = (handleStats(info) == 0);
        }
        else if (strcmp(command, "QUIT") == 0)
        {
            (void)sendLine(info->clientFd, "OK Goodbye");
            keepGoing = 0;
        }
        else
        {
            keepGoing = (sendLine(info->clientFd,
                                  "ERR Unknown command: %s", command) == 0);
        }
    }

    logMessage(state, "Client #%ld disconnected", info->clientId);
    unregisterClient(state, info->slot);
    free(info);
    return NULL;
}

/*
 * Function:      signalThread
 * Purpose:       Wait for Ctrl+C (SIGINT) or SIGTERM, then start a clean
 *                shutdown. Using sigwait in its own thread avoids unsafe
 *                work inside an asynchronous signal handler.
 * Preconditions: SIGINT and SIGTERM are blocked in every thread.
 * Postconditions: running is 0 and the listening socket is shut down,
 *                 which makes accept() in main return.
 */
static void *signalThread(void *arg)
{
    SignalArgs *args = arg;
    int         signalNumber;

    if (sigwait(&args->signals, &signalNumber) == 0)
    {
        logMessage(args->state, "Received %s, shutting down...",
                   (signalNumber == SIGINT) ? "SIGINT (Ctrl+C)" : "SIGTERM");
        pthread_mutex_lock(&args->state->lock);
        args->state->running = 0;
        pthread_mutex_unlock(&args->state->lock);
        shutdown(args->state->listenFd, SHUT_RDWR);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  Networking and server lifecycle                                    */
/* ------------------------------------------------------------------ */

/*
 * Function:      createListener
 * Purpose:       Create a TCP socket bound to every IPv4 interface.
 * Preconditions: port is a numeric string such as "9000".
 * Postconditions: Returns a listening socket, or -1 on failure.
 */
static int createListener(const char *port)
{
    struct addrinfo  hints;
    struct addrinfo *results;
    struct addrinfo *current;
    int              listenFd = -1;
    int              status;
    int              reuse = 1;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags    = AI_PASSIVE;            /* 0.0.0.0 = all interfaces */

    status = getaddrinfo(NULL, port, &hints, &results);
    if (status != 0)
    {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(status));
        return -1;
    }

    for (current = results; current != NULL; current = current->ai_next)
    {
        listenFd = socket(current->ai_family, current->ai_socktype,
                          current->ai_protocol);
        if (listenFd < 0)
        {
            continue;
        }
        setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        if (bind(listenFd, current->ai_addr, current->ai_addrlen) == 0 &&
            listen(listenFd, LISTEN_BACKLOG) == 0)
        {
            break;
        }
        perror("bind/listen");
        close(listenFd);
        listenFd = -1;
    }

    freeaddrinfo(results);
    return listenFd;
}

/*
 * Function:      startClient
 * Purpose:       Register a new connection and start its thread.
 * Preconditions: clientFd was returned by accept().
 * Postconditions: A detached client thread is running, or the
 *                 connection was refused and closed.
 */
static void startClient(ServerState *state, int clientFd,
                        const struct sockaddr_in *address)
{
    ClientInfo     *info;
    pthread_t       threadId;
    pthread_attr_t  attributes;

    info = malloc(sizeof(*info));
    if (info == NULL)
    {
        close(clientFd);
        return;
    }
    info->state    = state;
    info->clientFd = clientFd;
    inet_ntop(AF_INET, &address->sin_addr, info->address,
              sizeof(info->address));

    info->slot = registerClient(state, clientFd, &info->clientId);
    if (info->slot < 0)
    {
        (void)sendLine(clientFd, "ERR Server is full, try again later");
        logMessage(state, "Refused connection from %s (server full)",
                   info->address);
        close(clientFd);
        free(info);
        return;
    }

    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&threadId, &attributes, clientThread, info) != 0)
    {
        logMessage(state, "Could not create thread for %s", info->address);
        unregisterClient(state, info->slot);
        free(info);
    }
    pthread_attr_destroy(&attributes);
}

/*
 * Function:      acceptLoop
 * Purpose:       Accept new connections until shutdown begins.
 * Preconditions: state->listenFd is a listening socket.
 * Postconditions: Returns after the signal thread sets running to 0.
 */
static void acceptLoop(ServerState *state)
{
    struct sockaddr_in address;
    socklen_t          addressLength;
    int                clientFd;

    while (isRunning(state))
    {
        addressLength = sizeof(address);
        clientFd = accept(state->listenFd, (struct sockaddr *)&address,
                          &addressLength);
        if (clientFd < 0)
        {
            if (!isRunning(state))
            {
                break;
            }
            if (errno != EINTR && errno != ECONNABORTED)
            {
                logMessage(state, "accept failed (errno %d)", errno);
                sleep(1);
            }
            continue;
        }
        startClient(state, clientFd, &address);
    }
}

/*
 * Function:      waitForClients
 * Purpose:       Disconnect every client and wait (up to
 *                SHUTDOWN_WAIT_SEC) for their threads to finish.
 * Preconditions: running is 0.
 * Postconditions: All client threads have ended, or a warning is logged.
 */
static void waitForClients(ServerState *state)
{
    struct timespec deadline;
    int             remaining;
    int             i;

    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += SHUTDOWN_WAIT_SEC;

    pthread_mutex_lock(&state->lock);
    for (i = 0; i < MAX_CLIENTS; i++)
    {
        if (state->clientFds[i] >= 0)
        {
            shutdown(state->clientFds[i], SHUT_RDWR);  /* wakes blocked read */
        }
    }
    while (state->activeClients > 0)
    {
        if (pthread_cond_timedwait(&state->allClientsGone, &state->lock,
                                   &deadline) == ETIMEDOUT)
        {
            break;
        }
    }
    remaining = state->activeClients;
    pthread_mutex_unlock(&state->lock);

    if (remaining > 0)
    {
        logMessage(state, "Warning: %d client(s) did not finish in time",
                   remaining);
    }
}

/*
 * Function:      printUsage
 * Purpose:       Show command-line options.
 * Preconditions: program is argv[0].
 * Postconditions: Usage text is printed to stderr.
 */
static void printUsage(const char *program)
{
    fprintf(stderr,
            "Usage: %s [-p port] [-d storage_dir] [-l log_file]\n"
            "  -p  TCP port to listen on      (default %s)\n"
            "  -d  directory to store files   (default %s)\n"
            "  -l  log file                   (default %s)\n",
            program, DEFAULT_PORT, DEFAULT_STORAGE, DEFAULT_LOGFILE);
}

/*
 * Function:      main
 * Purpose:       Parse options, start the logger and signal threads,
 *                serve clients, and shut down cleanly.
 * Preconditions: None.
 * Postconditions: Returns EXIT_SUCCESS after a clean shutdown.
 */
int main(int argc, char *argv[])
{
    ServerState      state;
    LoggerArgs       loggerArgs;
    SignalArgs       signalArgs;
    struct sigaction ignoreAction;
    pthread_t        loggerId;
    pthread_t        signalId;
    const char      *port        = DEFAULT_PORT;
    const char      *storageDir  = DEFAULT_STORAGE;
    const char      *logPath     = DEFAULT_LOGFILE;
    FILE            *logFile;
    int              pipeFds[2];
    int              option;

    while ((option = getopt(argc, argv, "p:d:l:h")) != -1)
    {
        switch (option)
        {
            case 'p': port       = optarg; break;
            case 'd': storageDir = optarg; break;
            case 'l': logPath    = optarg; break;
            default:
                printUsage(argv[0]);
                return (option == 'h') ? EXIT_SUCCESS : EXIT_FAILURE;
        }
    }

    if (strlen(storageDir) >= STORAGE_LEN)
    {
        fprintf(stderr, "Storage directory path is too long\n");
        return EXIT_FAILURE;
    }
    if (mkdir(storageDir, 0755) < 0 && errno != EEXIST)
    {
        perror("mkdir storage directory");
        return EXIT_FAILURE;
    }
    initState(&state, storageDir);

    /* Ignore SIGPIPE so writing to a closed socket returns an error
       instead of killing the server. Block SIGINT/SIGTERM here; every
       thread created afterwards inherits this mask, and only the signal
       thread receives them through sigwait(). */
    memset(&ignoreAction, 0, sizeof(ignoreAction));
    ignoreAction.sa_handler = SIG_IGN;
    sigemptyset(&ignoreAction.sa_mask);
    sigaction(SIGPIPE, &ignoreAction, NULL);

    sigemptyset(&signalArgs.signals);
    sigaddset(&signalArgs.signals, SIGINT);
    sigaddset(&signalArgs.signals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &signalArgs.signals, NULL);
    signalArgs.state = &state;

    logFile = fopen(logPath, "a");
    if (logFile == NULL)
    {
        perror("fopen log file");
        return EXIT_FAILURE;
    }
    if (pipe(pipeFds) < 0)
    {
        perror("pipe");
        fclose(logFile);
        return EXIT_FAILURE;
    }
    state.logWriteFd   = pipeFds[1];
    loggerArgs.readFd  = pipeFds[0];
    loggerArgs.logFile = logFile;
    if (pthread_create(&loggerId, NULL, loggerThread, &loggerArgs) != 0)
    {
        fprintf(stderr, "Could not start logger thread\n");
        fclose(logFile);
        return EXIT_FAILURE;
    }

    state.listenFd = createListener(port);
    if (state.listenFd < 0)
    {
        logMessage(&state, "Could not listen on port %s", port);
        close(state.logWriteFd);
        pthread_join(loggerId, NULL);
        fclose(logFile);
        return EXIT_FAILURE;
    }
    if (pthread_create(&signalId, NULL, signalThread, &signalArgs) != 0)
    {
        fprintf(stderr, "Could not start signal thread\n");
        return EXIT_FAILURE;
    }

    logMessage(&state, "MiniCloud server listening on port %s (storage: %s/)",
               port, storageDir);
    logMessage(&state, "Press Ctrl+C to stop the server");

    acceptLoop(&state);              /* returns after Ctrl+C / SIGTERM */
    pthread_join(signalId, NULL);
    waitForClients(&state);

    logMessage(&state, "Server stopped cleanly");
    close(state.logWriteFd);         /* EOF on pipe -> logger thread exits */
    pthread_join(loggerId, NULL);

    fclose(logFile);
    close(state.listenFd);
    pthread_mutex_destroy(&state.lock);
    pthread_cond_destroy(&state.allClientsGone);
    return EXIT_SUCCESS;
}
