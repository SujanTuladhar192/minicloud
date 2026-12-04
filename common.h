/*
 * File:    common.h
 * Author:  Sujan Tuladhar
 * Date:    December 2026
 * Purpose: Shared constants and helper declarations used by both the
 *          MiniCloud server and the MiniCloud client.
 *
 * Protocol summary (text commands, one per line, binary file data):
 *   LIST                      -> OK, then "name size" lines, then END
 *   UPLOAD <name> <size>      -> READY, client sends <size> bytes, then OK/ERR
 *   DOWNLOAD <name>           -> OK <size>, then <size> bytes   (or ERR)
 *   DELETE <name>             -> OK / ERR
 *   STATS                     -> OK <server statistics>
 *   QUIT                      -> OK Goodbye
 */

#ifndef COMMON_H
#define COMMON_H

#include <stddef.h>
#include <sys/types.h>

#define DEFAULT_PORT    "9000"
#define LINE_MAX_LEN    512                     /* longest protocol line    */
#define NAME_MAX_LEN    128                     /* longest stored file name */
#define CHUNK_SIZE      4096                    /* bytes per read/write     */
#define MAX_FILE_SIZE   (100LL * 1024LL * 1024LL) /* 100 MB upload limit    */

int     writeAll(int fd, const void *buffer, size_t length);
int     sendLine(int fd, const char *format, ...);
ssize_t recvLine(int fd, char *buffer, size_t capacity);
int     copyBytes(int fromFd, int toFd, long long length);
int     isValidFileName(const char *name);

#endif /* COMMON_H */
