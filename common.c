/*
 * File:    common.c
 * Author:  Sujan Tuladhar
 * Date:    December 2026
 * Purpose: Low-level I/O helpers shared by the MiniCloud server and
 *          client: reliable writes, line-based reads, byte copying
 *          between file descriptors, and file name validation.
 */

#define _POSIX_C_SOURCE 200809L

#include "common.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/*
 * Function:      writeAll
 * Purpose:       Write every byte of a buffer to a file descriptor.
 *                write() may write fewer bytes than asked (common with
 *                sockets), so we loop until everything is written.
 * Preconditions: fd is open for writing; buffer holds length bytes.
 * Postconditions: Returns 0 when all bytes were written, -1 on error.
 */
int writeAll(int fd, const void *buffer, size_t length)
{
    const char *cursor    = buffer;
    size_t      remaining = length;

    while (remaining > 0)
    {
        ssize_t written = write(fd, cursor, remaining);

        if (written < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return -1;
        }
        cursor    += written;
        remaining -= (size_t)written;
    }
    return 0;
}

/*
 * Function:      sendLine
 * Purpose:       printf-style formatting of one protocol line, sent with
 *                a trailing newline.
 * Preconditions: fd is an open socket; format is a valid format string.
 * Postconditions: Returns 0 on success, -1 on error. Lines longer than
 *                 LINE_MAX_LEN are truncated.
 */
int sendLine(int fd, const char *format, ...)
{
    char    line[LINE_MAX_LEN];
    va_list args;
    int     length;

    va_start(args, format);
    length = vsnprintf(line, sizeof(line) - 1, format, args);
    va_end(args);

    if (length < 0)
    {
        return -1;
    }
    if (length > (int)sizeof(line) - 2)
    {
        length = (int)sizeof(line) - 2;
    }
    line[length] = '\n';
    return writeAll(fd, line, (size_t)length + 1);
}

/*
 * Function:      recvLine
 * Purpose:       Read one newline-terminated line from a socket. Reads one
 *                byte at a time so it never consumes file data that
 *                follows the line.
 * Preconditions: fd is an open socket; buffer has room for capacity bytes.
 * Postconditions: buffer holds the line without "\r\n". Returns the line
 *                 length, or -1 on error, end of file, or a line that is
 *                 too long.
 */
ssize_t recvLine(int fd, char *buffer, size_t capacity)
{
    size_t count = 0;
    char   ch;

    while (1)
    {
        ssize_t got = read(fd, &ch, 1);

        if (got < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return -1;
        }
        if (got == 0)                       /* peer closed connection */
        {
            return -1;
        }
        if (ch == '\n')
        {
            break;
        }
        if (ch == '\r')
        {
            continue;
        }
        if (count + 1 >= capacity)          /* line too long */
        {
            return -1;
        }
        buffer[count++] = ch;
    }
    buffer[count] = '\0';
    return (ssize_t)count;
}

/*
 * Function:      copyBytes
 * Purpose:       Copy exactly length bytes from one descriptor to another
 *                in CHUNK_SIZE pieces (socket -> file or file -> socket).
 * Preconditions: fromFd is readable, toFd is writable, length >= 0.
 * Postconditions: Returns 0 if all bytes were copied, -1 on error or if
 *                 the source ended early.
 */
int copyBytes(int fromFd, int toFd, long long length)
{
    char      chunk[CHUNK_SIZE];
    long long remaining = length;

    while (remaining > 0)
    {
        size_t  wanted = (remaining < CHUNK_SIZE) ? (size_t)remaining
                                                  : CHUNK_SIZE;
        ssize_t got    = read(fromFd, chunk, wanted);

        if (got < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            return -1;
        }
        if (got == 0)                       /* source ended too soon */
        {
            return -1;
        }
        if (writeAll(toFd, chunk, (size_t)got) < 0)
        {
            return -1;
        }
        remaining -= got;
    }
    return 0;
}

/*
 * Function:      isValidFileName
 * Purpose:       Allow only safe names: letters, digits, '.', '_' and '-',
 *                not starting with '.'. This blocks path traversal such as
 *                "../etc/passwd" and hides the server's temporary files.
 * Preconditions: name may be NULL.
 * Postconditions: Returns 1 if the name is safe, otherwise 0.
 */
int isValidFileName(const char *name)
{
    size_t length;
    size_t i;

    if (name == NULL)
    {
        return 0;
    }
    length = strlen(name);
    if (length == 0 || length >= NAME_MAX_LEN || name[0] == '.')
    {
        return 0;
    }
    for (i = 0; i < length; i++)
    {
        unsigned char ch = (unsigned char)name[i];

        if (!isalnum(ch) && ch != '.' && ch != '_' && ch != '-')
        {
            return 0;
        }
    }
    return 1;
}
