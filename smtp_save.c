#include <sys/types.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

#define PORT          2525
#define BACKLOG       5
#define MAX_LINE      1024
#define MAX_BODY      65536
#define STATE_CMD     0
#define STATE_DATA    1

// Variables globales para la sesión actual (simplificado para 1 cliente a la vez)
char client_ip[INET_ADDRSTRLEN] = "unknown";
char mail_from[256] = "unknown@localhost";
char rcpt_to[256]   = "root@localhost";

static void send_response(int fd, const char *msg) {
    write(fd, msg, strlen(msg));
}

// Extrae el correo de una línea tipo "MAIL FROM:<usuario@dominio.com>"
static void extract_email(const char *line, char *out, size_t out_size) {
    const char *start = strchr(line, '<');
    const char *end = strchr(line, '>');
    if (start && end && start < end) {
        size_t len = end - start - 1;
        if (len < out_size) {
            memcpy(out, start + 1, len);
            out[len] = '\0';
            return;
        }
    }
    // Si no hay formato <>, copiamos la línea tal cual (fallback)
    snprintf(out, out_size, "%s", line);
}

// ==============================================================================
// NIVEL 1: Añadir cabeceras formales (RFC 5322)
// ==============================================================================
static void build_formal_message(const char *raw_body, size_t raw_len, char *out_buf, size_t max_len) {
    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    char date_buf[64];
    strftime(date_buf, sizeof(date_buf), "%a, %d %b %Y %H:%M:%S %z", tm_info);
    
    long msg_id = (long)now ^ (long)getpid();

    int header_len = snprintf(out_buf, max_len,
        "Return-Path: <%s>\r\n"
        "Received: from %s (unknown [%s])\r\n"
        "\tby openbsd-relay (Syscall SMTP) with ESMTP;\r\n"
        "\t%s\r\n"
        "Message-ID: <%ld@openbsd-relay>\r\n"
        "Date: %s\r\n", 
        mail_from, client_ip, client_ip, date_buf, msg_id, date_buf);

    if (header_len > 0 && header_len + raw_len < max_len) {
        memcpy(out_buf + header_len, raw_body, raw_len);
        out_buf[header_len + raw_len] = '\0';
    }
}

// ==============================================================================
// NIVEL 2: Guardado manual en formato mbox (syscalls puras)
// ==============================================================================
static int save_mail_mbox(const char *message, size_t len, const char *to_addr) {
    char user[64];
    // Extraemos el nombre de usuario antes del @
    char *at = strchr(to_addr, '@');
    if (at) {
        size_t len_user = at - to_addr;
        if (len_user >= sizeof(user)) len_user = sizeof(user) - 1;
        memcpy(user, to_addr, len_user);
        user[len_user] = '\0';
    } else {
        snprintf(user, sizeof(user), "%s", to_addr);
    }

    char path[256];
    snprintf(path, sizeof(path), "/var/mail/%s", user);

    // Syscall: open
    int fd = open(path, O_CREAT | O_WRONLY | O_APPEND, 0600);
    if (fd < 0) return -1;

    // Línea "From " requerida por mbox
    time_t now = time(NULL);
    char from_line[256];
    int from_len = snprintf(from_line, sizeof(from_line), "From %s %s", mail_from, ctime(&now));
    
    write(fd, from_line, from_len);
    write(fd, message, len);
    write(fd, "\r\n\r\n", 4); // Doble salto para separar mensajes
    close(fd);
    return 0;
}

// ==============================================================================
// NIVEL 3: Entrega usando Syscalls (pipe, fork, dup2, execve)
// ==============================================================================
static int deliver_via_sendmail(const char *message, size_t len) {
    int pipefd[2];
    pid_t pid;

    // Syscall: pipe
    if (pipe(pipefd) == -1) return -1;

    // Syscall: fork
    pid = fork();
    if (pid == -1) return -1;

    if (pid == 0) {
        // Proceso hijo
        close(pipefd[1]); // Cerramos el extremo de escritura
        
        // Syscall: dup2 - Redirigimos stdin al pipe
        dup2(pipefd[0], STDIN_FILENO);
        close(pipefd[0]);

        // Syscall: execve - Ejecutamos sendmail (o mail)
        // -t lee los destinatarios de las cabeceras To:, Cc:, Bcc:
        char *argv[] = { "/usr/sbin/sendmail", "-t", "-i", NULL };
        extern char **environ;
        execve(argv[0], argv, environ);
        
        // Si execve falla, terminamos el hijo
        _exit(1);
    } else {
        // Proceso padre
        close(pipefd[0]); // Cerramos el extremo de lectura
        // Syscall: write - Escribimos el mensaje en el pipe
        write(pipefd[1], message, len);
        close(pipefd[1]);
        
        // Syscall: waitpid - Esperamos a que sendmail termine
        waitpid(pid, NULL, 0);
    }
    return 0;
}

// ==============================================================================
// SERVIDOR PRINCIPAL
// ==============================================================================
int main(void) {
    int listen_fd, client_fd;
    struct sockaddr_in server_addr, client_addr;
    socklen_t client_len = sizeof(client_addr);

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

    printf("SMTP Server (Niveles 1, 2 y 3) escuchando en puerto %d...\n", PORT);
    printf("Asegúrate de correrlo como root (sudo) para escribir en /var/mail/\n");

    while (1) {
        client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) continue;

        // Obtenemos la IP del cliente para la cabecera Received
        inet_ntop(AF_INET, &(client_addr.sin_addr), client_ip, INET_ADDRSTRLEN);

        send_response(client_fd, "220 openbsd-smtp ESMTP\r\n");

        int state = STATE_CMD;
        char raw_body[MAX_BODY];
        size_t body_len = 0;
        char read_buf[4096];
        size_t read_len = 0;
        int running = 1;

        while (running) {
            ssize_t n = read(client_fd, read_buf + read_len, sizeof(read_buf) - read_len - 1);
            if (n <= 0) break;
            read_len += n;
            read_buf[read_len] = '\0';

            char *line_start = read_buf;
            char *newline;

            while ((newline = strchr(line_start, '\n')) != NULL) {
                *newline = '\0';
                if (newline > line_start && *(newline - 1) == '\r') *(newline - 1) = '\0';
                char *line = line_start;
                line_start = newline + 1;

                if (state == STATE_CMD) {
                    if (strncmp(line, "HELO", 4) == 0 || strncmp(line, "EHLO", 4) == 0) {
                        send_response(client_fd, "250 OK\r\n");
                    } else if (strncmp(line, "MAIL FROM", 9) == 0) {
                        extract_email(line, mail_from, sizeof(mail_from));
                        send_response(client_fd, "250 OK\r\n");
                    } else if (strncmp(line, "RCPT TO", 7) == 0) {
                        extract_email(line, rcpt_to, sizeof(rcpt_to));
                        send_response(client_fd, "250 OK\r\n");
                    } else if (strcmp(line, "DATA") == 0) {
                        send_response(client_fd, "354 End data with <CR><LF>.<CR><LF>\r\n");
                        state = STATE_DATA;
                        body_len = 0;
                        raw_body[0] = '\0';
                    } else if (strcmp(line, "QUIT") == 0) {
                        send_response(client_fd, "221 Bye\r\n");
                        running = 0;
                        break;
                    } else {
                        send_response(client_fd, "250 OK\r\n");
                    }
                } else if (state == STATE_DATA) {
                    if (strcmp(line, ".") == 0) {
                        // FIN DEL MENSAJE: Aquí disparamos los 3 niveles
                        
                        char formal_msg[MAX_BODY + 1024];
                        
                        // NIVEL 1: Construir cabeceras
                        build_formal_message(raw_body, body_len, formal_msg, sizeof(formal_msg));
                        size_t formal_len = strlen(formal_msg);

                        // NIVEL 2: Guardar en mbox (syscalls open/write)
                        save_mail_mbox(formal_msg, formal_len, rcpt_to);

                        // NIVEL 3: Entregar a sendmail (syscalls pipe/fork/execve)
                        deliver_via_sendmail(formal_msg, formal_len);

                        send_response(client_fd, "250 OK: mensaje procesado y entregado\r\n");
                        state = STATE_CMD;
                    } else {
                        size_t len = strlen(line);
                        if (body_len + len + 2 < MAX_BODY) {
                            memcpy(raw_body + body_len, line, len);
                            body_len += len;
                            raw_body[body_len++] = '\r';
                            raw_body[body_len++] = '\n';
                            raw_body[body_len] = '\0';
                        }
                    }
                }
            }
            size_t remaining = strlen(line_start);
            memmove(read_buf, line_start, remaining);
            read_len = remaining;
        }
        close(client_fd);
    }
    close(listen_fd);
    return 0;
}
