/**
  ******************************************************************************
  * @file           : frimware_update.c
  * @writer         : Parnian
  * @version        : ver3.1
  * @date           : 05/09/29
  ******************************************************************************
**/
#ifdef _WIN32
#define _WIN32_WINNT 0x0601
#endif

#ifdef _WIN32 /* Windows: Winsock instead of sys/socket.h */
#include <winsock2.h>
#include <ws2tcpip.h>
#define MSG_NOSIGNAL 0
#else /* Linux */
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#endif
/*includes*/
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/time.h>
/*******************************************************************/
/*defines*/
#define SERVER_PORT   23
#define MAX_LINES     30
#define LINE_SIZE     512
#define LINE_BUF_SIZE 600
#define MAGIC         "0DF0C3A5"

/* ======================================================================== */
/*  client  + server     errors                                             */
/* ======================================================================== */
static const char *const server_errors[] =
{
    /* E0 */ "Flash erase failed (immediately or reported by the erase callback).",
    /* E1 */ "Timeout: the card received no data for 40 seconds.",
    /* E2 */ "Wrong target: the device ID is not the supported STM32F429.",
    /* E3 */ "The image does not start in the expected flash region (0x0800xxxx).",
    /* E4 */ "Invalid hex line: bad character, wrong length, bad record type, "
             "checksum error or incomplete-line timeout.",
    /* E5 */ "Flash programming failed. The update is aborted and the connection is closed.",
    /* E6 */ "The boot-bank option could not be changed. The card keeps running its current firmware.",
};
typedef enum
{
    E0, E1, E2, E3, E4, E5, E6,
    ok /* not an error */
} server_errors_t;

static const char *const client_errors[] =
{
    /*cli_err_1*/ "Invalid number of arguments",
    /*cli_err_2*/ "the cardtype is not valid(just 0x419 or 0x409)",
    /*cli_err_3*/ "invalid IP address or the ip is not in range ",
    /*cli_err_4*/ "sending failed",
    /*cli_err_5*/ "the hex files are not found(no hex file with suffix _SEC1 OR _SEC2 available)",
    /*cli_err_6*/ "faild to connect",
    /*cli_err_7*/ "Unknown reply from server",
    /*cli_err_8*/ "No reply",
    /*cli_err_9*/ "faild to open the hex",
    /*cli_err_10*/ "the reply not expected(in all steps)",
    /*cli_err_11*/ "timeout hited",
    /*cli_err_12*/ "connection closed",
    /*cli_err_13*/ "imcompatible line number that sent and ack no prefix"
};
/* ======================================================================== */
/*  main states                                                             */
/* ======================================================================== */
typedef enum
{
    CLIENT_VALIDATE_ARGS = 0, /* check IP, IP range, card type, folder     */
    CLIENT_CONNECT,           /* TCP connect                               */
    CLIENT_HANDSHAKE,         /* send RF, receive RS1 / RS2                */
    CLIENT_SELECT_FILE,       /* find *_SEC1.hex / *_SEC2.hex and load it  */
    CLIENT_VERIFY_HEX,        /* firmware ID: magic, card type, version    */
    CLIENT_TRANSFER,          /* finished successfully  */
    CLIENT_SWITCH_BANK,       /* send chbol, wait for the card to restart  */
    CLIENT_DONE               /* stopped with an error                     */
} client_state_t;
/* ======================================================================== */
/*  all card types                                                          */
/* ======================================================================== */
typedef enum
{
    MPC800 = 0xD3,
    TR6100 = 0xC3,
    Regen = 0xD9
} card_types;
/* ======================================================================== */
/*  for receive the acknowledge                                             */
/* ======================================================================== */
static int recv_ack(int sock, char *buf, size_t size, long no)
{
    char want[24];
    size_t want_len = (size_t)snprintf(want, sizeof(want), "A%ld", no);
    size_t got = 0;

    while (got < 2 || (got < want_len && memcmp(buf, want, got) == 0))
    {
        if (got >= size - 1)
            break;
        ssize_t n = recv(sock, buf + got, size - 1 - got, 0);
        if (n == 0)
            return -1;
        if (n < 0)
        {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return -2;
            return -3;
        }
        got += (size_t)n;

        /* drop '\r', '\n', '\0' or anything else in front of the message */
        size_t skip = 0;
        while (skip < got && buf[skip] != 'A' && buf[skip] != 'E')
            skip++;
        memmove(buf, buf + skip, got - skip);
        got -= skip;
    }
    buf[got] = '\0';
    return (int)got;
}
/* ======================================================================== */
/*  error detection                                                         */
/* ======================================================================== */
server_errors_t server_error_detect(char digit)
{
    switch (digit)
    {
        case '0': fprintf(stderr, "%s\n", server_errors[0]); return E0;
        case '1': fprintf(stderr, "%s\n", server_errors[1]); return E1;
        case '2': fprintf(stderr, "%s\n", server_errors[2]); return E2;
        case '3': fprintf(stderr, "%s\n", server_errors[3]); return E3;
        case '4': fprintf(stderr, "%s\n", server_errors[4]); return E4;
        case '5': fprintf(stderr, "%s\n", server_errors[5]); return E5;
        case '6': fprintf(stderr, "%s\n", server_errors[6]); return E6;
        default: return ok; /* e.g. 'F' from "EF" is not an error */
    }
}
/* ======================================================================== */
/*  checking the acknowledge                                            */
/* ======================================================================== */
/* Check the card's answer to line 'no'.
 * Returns  0 = "A<no>" (line written)
 *          1 = "EF"    (end-of-file record accepted)
 *         -1 = card error E0..E6 (message already printed), *err = its number
 *         -2 = wrong ack number or unknown reply                            */
static int check_ack(const char *buf, long no, int *err)
{
    int i;

    /* 1) an error anywhere in the reply wins ("A12E4" too) */
    for (i = 0; buf[i] != '\0' && buf[i + 1] != '\0'; i++)
    {
        if (buf[i] == 'E' && server_error_detect(buf[i + 1]) != ok)
        {
            *err = buf[i + 1] - '0';
            return -1;
        }
    }

    /* 2) end of file */
    if (buf[0] == 'E' && buf[1] == 'F')
        return 1;

    /* 3) "A<number>": is it the line we sent? */
    if (buf[0] == 'A' && isdigit((unsigned char)buf[1]))
    {
        long ack_no = strtol(&buf[1], NULL, 10);
        if (ack_no == no)
            return 0;
        fprintf(stderr, "%s: sent line %ld, card acknowledged A%ld\n",
                client_errors[12], no, ack_no);
        return -2;
    }

    fprintf(stderr, "%s: \"%s\" after line %ld\n", client_errors[6], buf, no);
    return -2;
}
/* ======================================================================== */
/*  find the magic number +extract the cardtype +version in very first 30 line */
/* ======================================================================== */
int find_card_info(const char *path, unsigned long *card_type, unsigned long *version)
{
    char text[MAX_LINES * LINE_SIZE]; /* all hex digits of the first 30 lines */
    char line[LINE_SIZE];
    char word[9]; /* 8 hex chars + '\0' */
    int len = 0;
    int line_no = 0;
    int i;
    FILE *fp = fopen(path, "r");
    if (fp == NULL)
        return -1;
    int err = 0;

    /* 1) read the first 30 lines and keep only the hex digits */
    while (line_no < MAX_LINES && fgets(line, sizeof(line), fp) != NULL)
    {
        line_no++;
        for (i = 0; line[i] != '\0'; i++)
        {
            /* skip a "0x" / "0X" prefix if there is one */
            if (isxdigit((unsigned char)line[i]))                     //validate the hex type
                text[len++] = (char)toupper((unsigned char)line[i]);  //convert lowercase to upper
        }
    }
    text[len] = '\0';
    fclose(fp);

    /* 2) search for the magic at 4-byte aligned positions (every 8 hex chars).
     *    We need 24 chars: magic (8) + card type (8) + version (8). */
    for (i = 0; i + 24 <= len; i += 8)
    {
        if (strncmp(&text[i], MAGIC, 8) == 0)
        {
            strncpy(word, &text[i + 8], 8);
            word[8] = '\0';
            *card_type = strtoul(word, NULL, 16);

            strncpy(word, &text[i + 16], 8);
            word[8] = '\0';
            *version = strtoul(word, NULL, 16);
            return 0;
        }
    }

    return -2;
}
/* ======================================================================== */
/*  end the whole buffer                                                    */
/* ======================================================================== */
static int send_all(int sock, const char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len)
    {
        ssize_t n = send(sock, buf + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0)
        {
            if (errno == EINTR) continue;
            perror("send");
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}
/* ======================================================================== */
/*  Receive exactly len bytes                                               */
/* ======================================================================== */
static int recv_exact(int sock, char *buf, size_t len)
{
    size_t got = 0;
    while (got < len)
    {
        ssize_t n = recv(sock, buf + got, len - got, 0);
        if (n == 0)
        {
            fprintf(stderr, "recv: server closed the connection\n");
            return -1;
        }
        if (n < 0)
        {
            if (errno == EINTR) continue;
            perror("recv");
            return -1;
        }
        got += (size_t)n;
    }
    return 0;
}
//between main and switch these variables:
int client_state;
int EXIT_USAGE = -1;
int DONE=0;
/*
*argv[0]=the program's name
*argv[1]= IP
*argv[2]= Cardtype
*argv[3]= Hex app1
*argv[4]= Hex app2
*/
int main(int argc, char *argv[])
{
    unsigned long card_type = 0;
    unsigned long version = 0;
    char reply_RS[4] = {0};
    char ACK[100000];
    const char *path = NULL;
    int sock = -1;
    long no = 0;
    char *end;
    int result;
    int r;
    int err = 0;
    while (1)
    {
        switch (client_state)
        {
            case CLIENT_VALIDATE_ARGS:

                if (argc == 5)
                {
                    card_type = strtoul(argv[2], &end, 16);  //string to unsigned long
                    if (end == argv[2] || *end != '\0' ||
                        (card_type != MPC800 && card_type != TR6100 && card_type != Regen))
                    {
                        fprintf(stderr, "%s\n", client_errors[1]);
                        return EXIT_USAGE;
                    }
                }
                else
                {
                    fprintf(stderr, "%s\n", client_errors[0]);
                    return EXIT_USAGE;
                    break;
                }
                client_state = CLIENT_CONNECT;
                break;

            case CLIENT_CONNECT:

                sock=socket(AF_INET, SOCK_STREAM, 0);
                if (sock < 0)
                {
                    fprintf(stderr, "%s\n", client_errors[5]);
                    return EXIT_USAGE;
                    break;
                }

                struct sockaddr_in addr;
                memset(&addr, 0, sizeof(addr));
                addr.sin_family = AF_INET;
                addr.sin_port = htons(SERVER_PORT);
                if (inet_pton(AF_INET, argv[1], &addr.sin_addr) != 1)  //It accepts only a proper IPv4 address
                {
                    fprintf(stderr, "%s\n", client_errors[2]);
                    close(sock);
                    return EXIT_USAGE;
                    break;
                }

                if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0)
                {
                    fprintf(stderr, "%s\n", client_errors[5]);
                    close(sock);
                    return EXIT_USAGE;
                }
                printf("Connected to server!\n");
                client_state = CLIENT_HANDSHAKE;
                break;

            case CLIENT_HANDSHAKE:

                if (send_all(sock, "RF", 2) < 0)
                {
                    fprintf(stderr, "%s\n", client_errors[3]);
                    close(sock);
                    return EXIT_USAGE;
                }
                printf("Start request (RF) sent.\n");
                if (recv_exact(sock, reply_RS, 3) < 0)
                {
                    fprintf(stderr, "%s\n", client_errors[7]);
                    close(sock);
                    return EXIT_USAGE;
                }
                printf("Server reply: %s\n", reply_RS);
                client_state = CLIENT_SELECT_FILE;
                break;

            case CLIENT_SELECT_FILE:

                if (strstr(reply_RS, "RS1") == NULL)
                {
                    path = argv[4];
                }
                else if (strstr(reply_RS, "RS2") == NULL)
                {
                    path = argv[3];
                }
                else
                {
                    fprintf(stderr, "%s\n", client_errors[7]);
                    close(sock);
                    return EXIT_USAGE;
                }
                client_state = CLIENT_VERIFY_HEX;
                break;

            case CLIENT_VERIFY_HEX:

                result = find_card_info(path, &card_type, &version);
                if (result == -1)
                {
                    fprintf(stderr, "%s\n", client_errors[4]);
                    close(sock);
                    return EXIT_USAGE;
                    break;
                }
                if (result == -2)
                {
                    printf("Magic 0x%s not found in the first %d lines\n", MAGIC, MAX_LINES);
                }

                printf("Card type : 0x%08lX\n", card_type);
                printf("Version   : 0x%08lX\n", version);
                client_state = CLIENT_TRANSFER;
                break;

            case CLIENT_TRANSFER:
            {
                FILE *fptr = fopen(path, "r");
                bool finished = false;
                bool is_eof;
                if (fptr == NULL)
                {
                    fprintf(stderr, "%s\n", client_errors[4]);
                    close(sock);
                    return EXIT_USAGE;
                    break;
                }
                printf("The file \"%s\" is now opened.\n", path);
                char line[LINE_BUF_SIZE];
                /* first ack: A0 = target is ready */
                while (fgets(line, sizeof(line), fptr) != NULL)
                {
                    size_t length = strlen(line);

                    /* Windows text mode turned "\r\n" into "\n" for us; on Linux a file
                     * with CRLF endings would keep the '\r'. Remove it so the target
                     * sees exactly the same bytes as before. */
                    if (length >= 2 && line[length - 2] == '\r' && line[length - 1] == '\n')
                    {
                        line[length - 2] = '\n';
                        line[length - 1] = '\0';
                        length--;
                    }

                    if (send_all(sock, line, length) < 0)
                    {
                        fprintf(stderr, "%s\n", client_errors[3]);
                        close(sock);
                        return EXIT_USAGE;
                        break;
                    }
                    no++;
                    printf("%ld\r", no);
                    fflush(stdout);  // '\r' alone does not flush on Linux
                    /* ---- check that the card acknowledged THIS line number ---- */
                    r = recv_ack(sock, ACK, sizeof(ACK), no);
                    if (r < 0)
                    {
                        fprintf(stderr, "\n%s after line %ld\n",
                                r == -2 ? client_errors[10] : client_errors[11], no);
                        fclose(fptr);
                        close(sock);
                        return EXIT_USAGE;
                    }
                    r = check_ack(ACK, no, &err);
                    if (r == -1) /* E0..E6 */
                    {
                        fprintf(stderr, "(card error E%d after line %ld)\n", err, no);
                        fclose(fptr);
                        close(sock);
                        return EXIT_USAGE;
                    }
                    if (r == -2) /* wrong number / unknown */
                    {
                        fclose(fptr);
                        close(sock);
                        return EXIT_USAGE;
                    }
                    if (r == 1 ) /* EF too early */
                    {
                        client_state = CLIENT_SWITCH_BANK;
                        break;
                    }

                }
                fclose(fptr);
                printf("\nAll %ld lines written.\n", no);
                break;
            }


            case CLIENT_SWITCH_BANK:
                if (send_all(sock, "chbol", 5) < 0)
                {
                    fprintf(stderr, "%s\n", client_errors[3]);
                    close(sock);
                    return EXIT_USAGE;
                    ;
                }
                printf("Switch request (chbol) sent.\n");
                client_state = CLIENT_DONE;
                return DONE;
                break;
            default:
                client_state = CLIENT_DONE;
                break;
        }
    }
}


