#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

#define PORT        2525
#define BACKLOG     5
#define MAILDIR     "/var/spool/smtp_relay"
#define MAIL_BODY_MAX 65536

static void send_response(int fd, const char *msg) {
    write(fd, msg, strlen(msg));
}

static int save_mail_maildir(const char *message, size_t len) {
    char path[512];
    snprintf(path, sizeof(path), "%s/new/%ld.%d",
             MAILDIR, (long)time(NULL), (int)getpid());

    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    if (fd < 0) return -1;

    ssize_t n = write(fd, message, len);
    close(fd);
    return (n == (ssize_t)len) ? 0 : -1;
}

int main(void) {
    int listen_fd, client_fd;
    struct sockaddr_in server_addr, client_addr;
    socklen_t client_len = sizeof(client_addr);
    char buffer[1024];
    ssize_t n;

    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { perror("socket"); exit(1); }

    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family      = AF_INET;
    server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    server_addr.sin_port        = htons(PORT);

    if (bind(listen_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        perror("bind"); exit(1);
    }
    if (listen(listen_fd, BACKLOG) < 0) {
        perror("listen"); exit(1);
    }

    write(1, "SMTP save server escuchando...\n", 31);

    while (1) {
        client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) { perror("accept"); continue; }

        send_response(client_fd, "220 openbsd-smtp ESMTP\r\n");

        while ((n = read(client_fd, buffer, sizeof(buffer) - 1)) > 0) {
            buffer[n] = '\0';

            if (strncmp(buffer, "HELO", 4) == 0 || strncmp(buffer, "EHLO", 4) == 0) {
                send_response(client_fd, "250 OK\r\n");

            } else if (strncmp(buffer, "MAIL FROM", 9) == 0) {
                send_response(client_fd, "250 OK\r\n");

            } else if (strncmp(buffer, "RCPT TO", 7) == 0) {
                send_response(client_fd, "250 OK\r\n");

            } else if (strncmp(buffer, "DATA", 4) == 0) {
                send_response(client_fd, "354 End data with <CR><LF>.<CR><LF>\r\n");

                char   mail_body[MAIL_BODY_MAX];
                size_t body_len    = 0;
                int    end_of_data = 0;

                mail_body[0] = '\0';

                while (!end_of_data &&
                       (n = read(client_fd, buffer, sizeof(buffer) - 1)) > 0) {
                    buffer[n] = '\0';

                    /* Acumulamos en mail_body */
                    if (body_len + (size_t)n < MAIL_BODY_MAX - 1) {
                        memcpy(mail_body + body_len, buffer, n);
                        body_len += n;
                        mail_body[body_len] = '\0';
                    }

                    /* Buscamos el terminador en TODO el cuerpo acumulado */
                    char *dot = strstr(mail_body, "\r\n.\r\n");
                    if (!dot) dot = strstr(mail_body, "\n.\r\n");
                    if (!dot) dot = strstr(mail_body, "\r\n.\n");
                    if (!dot) dot = strstr(mail_body, "\n.\n");
                    if (!dot && body_len == 2 &&
                        (strcmp(mail_body, ".\n") == 0)) {
                        dot = mail_body;  /* mensaje vacío */
                    }

                    if (dot) {
                        *dot = '\0';
                        body_len = (size_t)(dot - mail_body);
                        end_of_data = 1;
                    }
                }

                if (end_of_data &&
                    save_mail_maildir(mail_body, body_len) == 0) {
                    send_response(client_fd, "250 OK: mensaje guardado\r\n");
                } else {
                    send_response(client_fd, "451 Requested action aborted\r\n");
                }

            } else if (strncmp(buffer, "QUIT", 4) == 0) {
                send_response(client_fd, "221 Bye\r\n");
                break;

            } else if (strncmp(buffer, "RSET", 4) == 0 ||
                       strncmp(buffer, "NOOP", 4) == 0) {
                send_response(client_fd, "250 OK\r\n");

            } else {
                send_response(client_fd, "250 OK\r\n");
            }
        }
        close(client_fd);
    }

    close(listen_fd);
    return 0;
}
