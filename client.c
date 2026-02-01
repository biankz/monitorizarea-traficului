#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdbool.h>
#include <time.h>
#include <sys/select.h>

const char *ip = "127.0.0.1";
int port = 2025;

void error(const char *msg) {
    perror(msg);
    exit(EXIT_FAILURE);
}

int main(void) {
    int sockfd;
    struct sockaddr_in server; // structura folosita pt conectare 

    if ((sockfd = socket(AF_INET, SOCK_STREAM, 0)) == -1)
        error("socket");

    // umplem structura folosita pentru realizarea conexiunii cu serverul 
    server.sin_family = AF_INET;
    server.sin_addr.s_addr = inet_addr(ip);
    server.sin_port = htons(port);

    // conectam clientul la server
    if (connect(sockfd, (struct sockaddr *)&server, sizeof(server)) == -1)
        error("connect");

    srand(time(NULL));

    printf("[Client] Conectat la server %s:%d...\n", ip, port);

    char sendbuf[1024], recvbuf[1024];
    bool connected = false;

    int position = rand() % 1827 + 1;
    int speed = 50;
    time_t last_pos = time(NULL);
    time_t last_speed = time(NULL);

    while (true) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(STDIN_FILENO, &readfds);
        FD_SET(sockfd, &readfds); 

        struct timeval tv;
        tv.tv_sec = 1;
        tv.tv_usec = 0;

        int nfds;
        if (sockfd > STDIN_FILENO) 
            nfds = sockfd;
        else 
            nfds = STDIN_FILENO;

        if (select(nfds + 1, &readfds, NULL, NULL, &tv) < 0) {
            perror("select");
            break;
        }

        // serverul a trimis ceva
        if (FD_ISSET(sockfd, &readfds)) {
            int n;
            if ((n = recv(sockfd, recvbuf, sizeof(recvbuf) - 1, 0)) < 0)
                error("recv");
            recvbuf[n] = '\0';
            printf("\n[Server] %s", recvbuf);

            printf("> ");
            fflush(stdout);

            if (strstr(recvbuf, "Te-ai conectat")) {
                connected = true;

                snprintf(sendbuf, sizeof(sendbuf), "position %d\n", position);
                send(sockfd, sendbuf, strlen(sendbuf), 0);
                printf("[Client] %s", sendbuf);

                snprintf(sendbuf, sizeof(sendbuf), "speed %d\n", speed);
                send(sockfd, sendbuf, strlen(sendbuf), 0);
                printf("[Client] %s", sendbuf);

                last_pos = time(NULL);
                last_speed = time(NULL);
            }

            if(strstr(recvbuf, "Te-ai delogat") != NULL) 
                connected = false;
            
        }

        // utilizatorul a tastat ceva
        if(FD_ISSET(STDIN_FILENO, &readfds)) {
            printf("> ");
            fflush(stdout);
            if (fgets(sendbuf, sizeof(sendbuf), stdin) == NULL) {
                printf("[Client] EOF pe stdin. Ies...\n");
                break;
            }
            if (strchr(sendbuf, '\n') == NULL) {
                size_t len = strlen(sendbuf);
                sendbuf[len] = '\n';
                sendbuf[len + 1] = '\0';
            }        
            if (send(sockfd, sendbuf, strlen(sendbuf), 0) < 0)
                error("send");
        }

        time_t now = time(NULL);

        // trimitere automata pozitie
        if (connected && now - last_pos >= 60) {
            position += ((rand() % 5) - 2); // maxim 2 strazi diferenta fata de pozitia anterioara
            if (position < 1) position = 1;
            if (position > 1827) position = 1827;

            snprintf(sendbuf, sizeof(sendbuf), "position %d\n", position);
            send(sockfd, sendbuf, strlen(sendbuf), 0);
            printf("[Client] %s", sendbuf);

            last_pos = now;
        }

        // trimitere automata viteza
        if (connected && now - last_speed >= 60) {
            speed += ((rand() % 21) - 10); // maxim +/- 10km/h fata de viteza anterioara
            if (speed < 0) speed = 0;
            if (speed > 150) speed = 150;

            snprintf(sendbuf, sizeof(sendbuf), "speed %d\n", speed);
            send(sockfd, sendbuf, strlen(sendbuf), 0);
            printf("[Client] %s", sendbuf);
            
            last_speed = now;
        }
    }
    close(sockfd);
    return 0;
}