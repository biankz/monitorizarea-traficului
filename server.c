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
#include <signal.h>
#include <sqlite3.h>
#include <time.h>
#include <curl/curl.h>
#include <limits.h>

const char *ip = "127.0.0.1";
int port = 2025;

static sqlite3 *db_traffic = NULL;
static sqlite3 *db_users = NULL;

static const char *OWM_API_KEY = NULL;

//structura in care strang raspunsul http (json)
typedef struct {
    char* data;
    size_t size;
} httpRespBuf;

typedef enum {
    MENU = 0,
    GUEST = 1,
    LOGGED = 2
} AuthStage;

typedef struct {
    int street_id;
    int speed;

    int sub_weather;
    int sub_sports;
    int sub_fuel;

    int user_id;
    AuthStage authStage;
} ClientState;
static ClientState st[FD_SETSIZE]; // FD_SETSIZE garanteaza ca st[fd] este sigur pt orice fd folosit de select

static void get_street_name(int street_id, char* result, size_t result_size);

void error(const char *msg) {
    perror(msg);
    exit(EXIT_FAILURE);
}

int register_user(sqlite3* db, const char* username, const char* password) {
    sqlite3_stmt* statement = NULL;
    const char* sql = "INSERT INTO users(username, password) VALUES(?, ?);";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK) {
        return -1;
    }

    sqlite3_bind_text(statement, 1, username, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(statement, 2, password, -1, SQLITE_TRANSIENT);

    int step_result = sqlite3_step(statement);

    if(step_result == SQLITE_DONE) {
    sqlite3_finalize(statement);
        return 0;
    }
    if(step_result == SQLITE_CONSTRAINT) { // username exista deja
        sqlite3_finalize(statement);
        return 1;
    }
    sqlite3_finalize(statement);
    return -1;
}

int user_login(sqlite3* db, const char* username, const char* password, int* user_id) {
    *user_id = -1;

    sqlite3_stmt* statement = NULL;
    const char* sql = "SELECT user_id "
                      "FROM users "
                      "WHERE username=? AND password=?;";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK) {
        return -1;
    }

    sqlite3_bind_text(statement, 1, username, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(statement, 2, password, -1, SQLITE_TRANSIENT);

    int step_result = sqlite3_step(statement);


    if(step_result == SQLITE_ROW) {
        *user_id = sqlite3_column_int(statement, 0);
 
        sqlite3_finalize(statement);
        return 0; // ok
    }
    sqlite3_finalize(statement);
    return 1; // gresit
}

int ensure_subscriptions_row(sqlite3* db, int user_id) {
    sqlite3_stmt* statement = NULL;
    const char* sql = "INSERT OR IGNORE INTO subscriptions(user_id, sub_weather, sub_sports, sub_fuel) "
                      "VALUES(?, 0, 0, 0);";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK) 
        return -1;
    sqlite3_bind_int(statement, 1, user_id);

    if(sqlite3_step(statement) == SQLITE_DONE) {
        sqlite3_finalize(statement);
        return 0;
    }
    sqlite3_finalize(statement);
    return -1;
}

int load_subscriptions(sqlite3* db, int user_id, ClientState* cs) {
    sqlite3_stmt* statement = NULL;
    const char* sql = "SELECT sub_weather, sub_sports, sub_fuel "
                      "FROM subscriptions WHERE user_id=?;";

    if(sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK)
        return -1;
    sqlite3_bind_int(statement, 1, user_id);

    if(sqlite3_step(statement) == SQLITE_ROW) {
        cs->sub_weather = sqlite3_column_int(statement, 0);
        cs->sub_sports = sqlite3_column_int(statement, 1);
        cs->sub_fuel = sqlite3_column_int(statement, 2);
        sqlite3_finalize(statement);
        return 1;
    } 
    sqlite3_finalize(statement);
    return 0;
}

int save_subscriptions(sqlite3 *db, int user_id, const ClientState *cs) {
    sqlite3_stmt* statement = NULL;
    const char *sql = "UPDATE subscriptions "
                      "SET sub_weather=?, sub_sports=?, sub_fuel=? "
                      "WHERE user_id=?;";

    if (sqlite3_prepare_v2(db, sql, -1, &statement, NULL) != SQLITE_OK) 
        return -1;

    sqlite3_bind_int(statement, 1, cs->sub_weather);
    sqlite3_bind_int(statement, 2, cs->sub_sports);
    sqlite3_bind_int(statement, 3, cs->sub_fuel);
    sqlite3_bind_int(statement, 4, user_id);

    if (sqlite3_step(statement) == SQLITE_DONE) {
        sqlite3_finalize(statement);
        return 0;
    }
    sqlite3_finalize(statement);
    return -1;
}

// curl apeleaza fct de mai jos automat de fiecare data cand primeste date
static size_t http_response_callback(void* incoming_data, size_t element_size, size_t element_count, void* user_ptr) {
    size_t bytes = element_size * element_count;
    httpRespBuf* buffer = (httpRespBuf*)user_ptr;

    char* new_ptr = realloc(buffer->data, buffer->size + bytes + 1);
    if(new_ptr==NULL)  
        return 0;
    buffer->data = new_ptr;
    memcpy(buffer->data + buffer->size, incoming_data, bytes);
    buffer->size += bytes;
    buffer->data[buffer->size] = '\0';
    return bytes;
}

static bool extract_temp_from_json(const char* json, double* temp_result) {
    const char *p = strstr(json, "\"temp\":");
    if (!p)
        return false;

    if (sscanf(p, "\"temp\":%lf", temp_result) == 1) 
        return true;
    return false;
}

static bool extract_description_from_json(const char* json, char* description_result, size_t result_size) {
    const char *p = strstr(json, "\"description\":");
    if (!p)
        return false;

    char tmp[128] = {0};
    if(sscanf(p, "\"description\":\"%127[^\"]\"", tmp) == 1) {
        strncpy(description_result, tmp, result_size - 1);
        description_result[result_size - 1] = '\0';
        return true;
    }
    return false;
}

static bool get_weather(char* result, size_t result_size) {
    if(OWM_API_KEY == NULL) {
        snprintf(result, result_size, "Eroare: OWM_API_KEY lipseste.\n");
        return false;
    }

    static char message[256];
    static time_t cached_at = 0;
    time_t now = time(NULL);
    if (cached_at != 0 && (now - cached_at) < 60 && message[0] != '\0') {
        snprintf(result, result_size, "%s", message);
        return true;
    }

    CURL* curl = curl_easy_init();
    if(!curl) {
        snprintf(result, result_size, "Eroare: initializarea curl a esuat.\n");
        return false;
    }

    char url[256];
    snprintf(url, sizeof(url), "https://api.openweathermap.org/data/2.5/weather?q=Iasi,RO&appid=%s&units=metric&lang=ro", OWM_API_KEY);

    httpRespBuf response;
    response.data = malloc(1);
    response.size = 0;

    curl_easy_setopt(curl, CURLOPT_URL, url); // ce url sa ceara curl
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_response_callback); // ce fct sa apeleze curl cand primeste date
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response); // ce ptr sa paseze callback ului
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L); // timeout de 10 sec sa nu se blocheze serverul prea mult

    CURLcode res = curl_easy_perform(curl); // exec requestul
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code); // codul http
    curl_easy_cleanup(curl); // eliberam handler ul 
    if (res != CURLE_OK || http_code != 200) {
        snprintf(result, result_size, "Eroare API (http=%ld).\n", http_code);
        free(response.data);
        return true;
    }

    double temperature = 0.0;
    char description[128];
    strcpy(description, "Necunoscut.");
    extract_temp_from_json(response.data, &temperature);
    extract_description_from_json(response.data, description, sizeof(description));
    snprintf(message, sizeof(message), "Iasi: %.1f°C, %s\n", temperature, description);
    cached_at = now;
    snprintf(result, result_size, "%s", message);

    free(response.data);
    return true;
}

static void broadcast_weather_to_subscribers(fd_set *actfds, int *nfds, int listenfd) {
    char wbuf[256];
    if(!get_weather(wbuf, sizeof(wbuf)))
        return;

    for(int fd = 0; fd <= *nfds; fd++) {
        if (fd == listenfd) continue;
        if (!FD_ISSET(fd, actfds)) continue;
        if (!st[fd].sub_weather) continue;

        send(fd, wbuf, strlen(wbuf), 0);
    }
}

static bool get_fuel_info(int client_street_id, char *name, size_t name_size, int* station_street_id, double* petrol, double* diesel) {
    sqlite3_stmt *statement = NULL;
    const char* query = "SELECT service_name, street_id, petrol_price, diesel_price "
                        "FROM gas_stations "
                        "ORDER BY ABS(street_id - ?1) "
                        "LIMIT 1;";
    if(sqlite3_prepare_v2(db_traffic, query, -1, &statement, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_int(statement, 1, client_street_id);

    bool ok = false;

    if(sqlite3_step(statement) == SQLITE_ROW) {
        const unsigned char* n = sqlite3_column_text(statement, 0);
        if(n) {
            strncpy(name, (const char*)n, name_size - 1);
            name[name_size - 1] = '\0';
        } 
        else {
            strncpy(name, "necunoscut", name_size - 1);
            name[name_size - 1] = '\0';
        }
        *station_street_id = sqlite3_column_int(statement, 1);
        *petrol = (sqlite3_column_type(statement, 2) == SQLITE_NULL) ? -1.0 : sqlite3_column_double(statement, 2);
        *diesel = (sqlite3_column_type(statement, 3) == SQLITE_NULL) ? -1.0 : sqlite3_column_double(statement, 3);

        ok = true;
    }
    sqlite3_finalize(statement);
    return ok;
}

static void broadcast_fuel_to_subscribers(fd_set *actfds, int *nfds, int listenfd) {
    for(int fd = 0; fd <= *nfds; fd++) {
        if (fd == listenfd) continue;
        if (!FD_ISSET(fd, actfds)) continue;
        if (!st[fd].sub_fuel) continue;

        if (st[fd].street_id <= 0) continue;

        char name[128];
        int station_street_id = -1;
        double petrol = -1.0, diesel = -1.0;

        if (get_fuel_info(st[fd].street_id, name, sizeof(name), &station_street_id, &petrol, &diesel)) {
            char street_name[128];
            get_street_name(station_street_id, street_name, sizeof(street_name));
            if (street_name[0] == '\0')
                strcpy(street_name, "necunoscuta");

            char msg[512];
            snprintf(msg, sizeof(msg), "Aproape: %s (%s) | Benzina: %.2f | Motorina: %.2f\n", name, street_name, petrol, diesel);

            send(fd, msg, strlen(msg), 0);
        }
    }
}

static void get_sport_events(int fd, int radius, int limit) {
    if (st[fd].street_id <= 0) return;

    sqlite3_stmt* statement = NULL;
    const char *query =
        "SELECT title, description, street_id "
        "FROM sport_events "
        "WHERE ABS(street_id - ?1) <= ?2 "
        "ORDER BY ABS(street_id - ?1) ASC "
        "LIMIT ?3;";

    if (sqlite3_prepare_v2(db_traffic, query, -1, &statement, NULL) != SQLITE_OK) {
        const char *m = "Eroare: nu se pot citi sport_events.\n";
        send(fd, m, strlen(m), 0);
        return;
    }

    sqlite3_bind_int(statement, 1, st[fd].street_id); // pozitia clientului
    sqlite3_bind_int(statement, 2, radius); // raza
    sqlite3_bind_int(statement, 3, limit); // limita

    char msg[2048];
    int used = 0;

    used += snprintf(msg + used, sizeof(msg) - used, "Evenimente in zona: \n");

    int found = 0;

    while(sqlite3_step(statement) == SQLITE_ROW) {
        const unsigned char *title = sqlite3_column_text(statement, 0);
        const unsigned char *description  = sqlite3_column_text(statement, 1);
        int event_street_id = sqlite3_column_int(statement, 2);

        char street_name[128];
        get_street_name(event_street_id, street_name, sizeof(street_name));
        if (street_name[0] == '\0') 
            strcpy(street_name, "necunoscuta");

        if (used >= (int)sizeof(msg) - 200) 
            break;

        used += snprintf(msg + used, sizeof(msg) - used, " - %s | %s | %s\n", title, street_name, description);

        found++;
    }
    sqlite3_finalize(statement);

    if(!found) {
        const char *m = "Nu sunt evenimente sportive in apropiere.\n";
        send(fd, m, strlen(m), 0);
        return;
    }
    send(fd, msg, strlen(msg), 0);
}

static void broadcast_sports_to_subscribers(fd_set *actfds, int *nfds, int listenfd) {
    const int RADIUS = 30;
    const int LIMIT = 7;

    for(int fd = 0; fd <= *nfds; fd++) {
        if (fd == listenfd) continue;
        if (!FD_ISSET(fd, actfds)) continue;
        if (!st[fd].sub_sports) continue;

        get_sport_events(fd, RADIUS, LIMIT);
    }
}

static int get_street_max_speed(int street_id) {
    sqlite3_stmt *statement = NULL;
    int max_speed = -1;
    const char *query = "SELECT max_speed " 
                        "FROM streets " 
                        "WHERE id = ?1;";
    if(sqlite3_prepare_v2(db_traffic, query, -1, &statement, NULL) != SQLITE_OK) 
        exit(EXIT_FAILURE);
    sqlite3_bind_int(statement, 1, street_id);
    if(sqlite3_step(statement) == SQLITE_ROW) 
        max_speed = sqlite3_column_int(statement, 0);
    sqlite3_finalize(statement);
    return max_speed;
}

static void get_street_name(int street_id, char* result, size_t result_size) {
    sqlite3_stmt *statement = NULL;
    result[0] = '\0';
    const char *query = "SELECT street_name " 
                        "FROM streets " 
                        "WHERE id = ?1;";
    if(sqlite3_prepare_v2(db_traffic, query, -1, &statement, NULL) != SQLITE_OK) 
        return;
    sqlite3_bind_int(statement, 1, street_id);
    if(sqlite3_step(statement) == SQLITE_ROW) {
        const unsigned char* name = sqlite3_column_text(statement, 0);
        if (name) {
            strncpy(result, (const char*)name, result_size-1);
            result[result_size - 1] = '\0';
        }
    }
    sqlite3_finalize(statement);
}

static void broadcast_all(fd_set *actfds, int *nfds, int listenfd, const char *msg, size_t msg_len) {
    for(int dest = 0; dest <= *nfds; dest++) {
        if(dest == listenfd) continue;
        if(!FD_ISSET(dest, actfds)) continue;

        if(write(dest, msg, msg_len) < 0) {
            perror("[Server] Eroare la write() (broadcast)");
            // scoatem clientul din lista activa
            close(dest);
            FD_CLR(dest, actfds);
            // refacem nfds daca era maximul
            if (dest == *nfds)
                while(*nfds > 0 && !FD_ISSET(*nfds, actfds))  
                    (*nfds)--;
        }
    }
}

bool process_command(int fd, char *msg, fd_set *actfds, int *nfds, int listenfd) {
    char sendbuf[1024];

    size_t len = strlen(msg);
    while (len > 0 && msg[len - 1] == '\n')
        msg[len-- - 1] = '\0';

    if (msg[0] == '\0')
        return false;

    printf("[Server] Am primit de la fd=%d: \"%s\"\n", fd, msg);

    char *parts[10];
    int cnt = 0;
    char *p = strtok(msg, " ");
    while (p != NULL) {
        parts[cnt++] = p;
        p = strtok(NULL, " ");
    }

    if (!cnt)
        return false;

    char *command = parts[0];

    ClientState* cs = &st[fd];

    if(cs->authStage == MENU) {
        if(strcmp(command, "guest") == 0) {
            cs->authStage = GUEST;
            cs->user_id = -1;

            send(fd, "Te-ai conectat ca guest.\n", 25, 0);
            cs->sub_fuel = cs->sub_sports = cs->sub_weather = 0;
            return false;
        }
        else if(strcmp(command, "login") == 0) {
            if (cnt!=3) {
                if (send(fd, "error login\n", 13, 0) < 0)
                return false;
            }
            const char *user = parts[1];
            const char *pass = parts[2];

            int user_id;
            int conn = user_login(db_users, user, pass, &user_id);

            if(conn == 0) {
                cs->authStage = LOGGED;
                cs->user_id = user_id;
                
                ensure_subscriptions_row(db_users, user_id);
                load_subscriptions(db_users, user_id, cs);

                char out[128];
                snprintf(out, sizeof(out), "Te-ai conectat cu succes!\n");
                send(fd, out, strlen(out), 0);
            }
            else 
                send(fd, "Username sau parola gresite!\n", 29, 0);

            return false;
        }
        else if(strcmp(command, "register") == 0) {
            if (cnt!=3) {
                if (send(fd, "error register\n", 16, 0) < 0)
                return false;
            }

            const char *user = parts[1];
            const char *pass = parts[2];

            int conn = register_user(db_users, user, pass);
            if(conn == 0) {
                send(fd, "Te-ai inregistrat cu succes!\n", 29, 0);
            }
            else if(conn==1) {
                send(fd, "Acest username deja exista.\n", 28, 0);
            }
            else send(fd, "error registerFailed\n", 15, 0);
            return false;
        }
        send(fd, "Alege: login/register/guest.\n", 29, 0);
        return false;
    }
    else {
        // speed <viteza>
        if(strcmp(command, "speed") == 0) {
            if (cnt != 2) {
                if (send(fd, "error wrongParameters\n", 23, 0) < 0)
                    return true;
            } else {
                int v = atoi(parts[1]);

                if (v < 0 || v > 250) {
                    if (send(fd, "error invalidSpeed\n", 19, 0) < 0)
                        return true;
                } else {
                    printf("[Server] fd=%d viteza=%d km/h\n", fd, v);
                    fflush(stdout);

                    st[fd].speed = v;

                    int speed_limit = get_street_max_speed(st[fd].street_id);

                    if(st[fd].speed <= speed_limit) {
                        sprintf(sendbuf, "Viteza ta: %d km/h. OK!\n", st[fd].speed);
                    }
                    else {
                        sprintf(sendbuf, "Viteza ta: %d km/h. Incetineste!\n", st[fd].speed);
                    }

                    if (send(fd, sendbuf, strlen(sendbuf), 0) < 0)
                        return true;
                }
            }
        }

        // position <sector>
        else if (strcmp(command, "position") == 0) {
            if (cnt < 2) {
                if (send(fd, "error missingParameters\n", 24, 0) < 0)
                    return true;
            } else {
                int pos = atoi(parts[1]);
                st[fd].street_id = pos;

                int speed_limit = get_street_max_speed(st[fd].street_id);
                char street_name[100];
                get_street_name(st[fd].street_id, street_name, sizeof(street_name));

                sprintf(sendbuf, "Pe: %s. Limita de viteza: %d km/h.\n", street_name, speed_limit);

                if (send(fd, sendbuf, strlen(sendbuf), 0) < 0)
                    return true;
            }
        }
        // incident <tip> [strada]
        else if (strcmp(command, "incident") == 0) {
            if (cnt < 2) {
                send(fd, "error usage: incident <tip> [street]\n", 38, 0);
                return true;
            }
            else {
                const char* incident_type = parts[1];
                int street_id = -1;
                if (cnt >= 3) {
                    street_id = atoi(parts[2]);
                    if (street_id <= 0) {
                        send(fd, "error street must be numeric id\n", 32, 0);
                        return true;
                    }
                }
                else {
                    if (st[fd].street_id <= 0) {
                        send(fd, "error noPosition (send position first)\n", 39, 0);
                        return true;
                    }
                    else street_id = st[fd].street_id;
                }
                char street_name[128];
                get_street_name(street_id, street_name, sizeof(street_name));
                if(street_name[0] == '\0') 
                    strcpy(street_name, "strada necunoscuta");
                
                char incident_msg[256];
                int msg_len = snprintf(incident_msg, sizeof(incident_msg), "!! Incident raportat: %s pe %s.\n", incident_type, street_name);
                broadcast_all(actfds, nfds, listenfd, incident_msg, (size_t)msg_len);
                return false;
            }
        }
        // subscribe <optiune>
        else if (strcmp(command, "subscribe") == 0) {
            if (cnt != 2) {
                if (send(fd, "error wrongParameters\n", 23, 0) < 0)
                    return true;
            } 
            else {
                const char* service = parts[1];
                if(strcmp(service, "weather") == 0) {
                    cs->sub_weather = 1;
                    send(fd, "Ai activat cu succes alertele de vreme!\n", strlen("Ai activat cu succes alertele de vreme!\n"), 0);
                }
                else if(strcmp(service, "fuel") == 0) {
                    cs->sub_fuel = 1;
                    send(fd, "Ai activat cu succes alertele de pret la carburant!\n", strlen("Ai activat cu succes alertele de pret la carburant!\n"), 0);
                }
                else if(strcmp(service, "sports") == 0) {
                    cs->sub_sports = 1;
                    send(fd, "Ai activat cu succes alertele de trafic pentru evenimente sportive!\n", strlen("Ai activat cu succes alertele de trafic pentru evenimente sportive!\n"), 0);
                }
                else {
                    send(fd, "error unknownService\n", 21, 0);
                }
                if (cs->authStage == LOGGED && cs->user_id > 0) {
                    save_subscriptions(db_users, cs->user_id, cs);
                }
                return 0;
            }
        }
        // unsubscribe <optiune>
        else if (strcmp(command, "unsubscribe") == 0) {
            if (cnt != 2) {
                if (send(fd, "error wrongParameters\n", 23, 0) < 0)
                    return true;
            } 
            else {
                const char* service = parts[1];
                if(strcmp(service, "weather") == 0) {
                    cs->sub_weather = 0;
                    send(fd, "Am dezactivat alertele de vreme!\n", strlen("Am dezactivat alertele de vreme!\n"), 0);
                }
                else if(strcmp(service, "fuel") == 0) {
                    cs->sub_fuel = 0;
                    send(fd, "Am dezactivat alertele de pret la carburant!\n", strlen("Am dezactivat alertele de pret la carburant!\n"), 0);
                }
                else if(strcmp(service, "sports") == 0) {
                    cs->sub_sports = 0;
                    send(fd, "Am dezactivat alertele de trafic pentru evenimente sportive!\n", strlen("Am dezactivat alertele de trafic pentru evenimente sportive!\n"), 0);
                }
                else {
                    send(fd, "error unknownService\n", 21, 0);
                }
            }
            if (cs->authStage == LOGGED && cs->user_id > 0) {
                save_subscriptions(db_users, cs->user_id, cs);
            }
            return 0;
        }
        // quit
        else if (strcmp(command, "quit") == 0) {
            if (send(fd, "confirm quit\n", 13, 0) < 0)
                return true;
            return true;
        }
        // delogare
        else if (strcmp(command, "logout") == 0) {
            cs->authStage = MENU;
            cs->user_id = -1;
            
            const char *m =
                "Te-ai delogat.\n"
                "Alege: login/register/guest.\n";
            send(fd, m, strlen(m), 0);
            return false;
        }
        // comanda necunoscuta
        else {
            if (send(fd, "error invalidCommand\n", 21, 0) < 0)
                return true;
        }
    }

    return false; // pastram conexiunea deschisa
}

bool handle_command(int fd, fd_set *actfds, int *nfds, int listenfd) {
    char msg[1024];
    // citim ce a trimis clientul
    ssize_t n;
    if ((n = recv(fd, msg, sizeof(msg) - 1, 0)) < 0)
        error("recv");
    msg[n] = '\0';

    char *ptr = msg;
    bool disconnect = false;
    while (*ptr && !disconnect) {
        char *end = strchr(ptr, '\n');
        if (!end) break;
        *end = '\0';
        char cmd[1024];
        strcpy(cmd, ptr);
        disconnect = process_command(fd, cmd, actfds, nfds, listenfd);
        ptr = end + 1;
    }

    return disconnect;
}

// functie de convertire a adresei IP a clientului in sir de caractere
char *conv_addr(struct sockaddr_in address) {
    static char str[25];
    char port[7];
    // adresa IP a clientului 
    strcpy(str, inet_ntoa(address.sin_addr));
    // portul utilizat de client
    bzero(port, 7);
    sprintf(port, ":%d", ntohs(address.sin_port));
    strcat(str, port);
    return(str);
}

int main(void) {
    FILE *fp = fopen(".env", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof(line), fp)) {
            if (strstr(line, "OWM_API_KEY=") == line) {
                char *value = strchr(line, '=') + 1;
                value[strcspn(value, "\n")] = 0;
                setenv("OWM_API_KEY", value, 1);
                break;
            }
        }
        fclose(fp);
    }

    OWM_API_KEY = getenv("OWM_API_KEY");
    if (!OWM_API_KEY)
        error("OWM_API_KEY not set.\n");

    signal(SIGPIPE, SIG_IGN); // clientii morti nu pot inchide serverul la broadcast
 
    int sockfd, client;
    struct sockaddr_in server, from;
    fd_set readfds, actfds; // multimea descriptorilor de citire si a descriptorilor activi
    int nfds;
    int optval = 1;
    struct timeval tv;

    printf("[Server] Server pornit pe portul %d\n", port);
    fflush(stdout);

    if (sqlite3_open("trafic.sqlite", &db_traffic) != SQLITE_OK) {
        fprintf(stderr, "Nu am putut deschide baza de date: %s\n", sqlite3_errmsg(db_traffic));
        exit(EXIT_FAILURE);
    }
    if (sqlite3_open("users.sqlite", &db_users) != SQLITE_OK) {
        fprintf(stderr, "Nu am putut deschide baza de date: %s\n", sqlite3_errmsg(db_traffic));
        exit(EXIT_FAILURE);
    }

    if ((sockfd = socket(AF_INET, SOCK_STREAM, 0)) == -1) 
        error("socket");

    // setam pt socket optiunea de a reutiliza portul 
    if (setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval)) == -1) 
        error("setsockopt");

    server.sin_family = AF_INET;
    server.sin_port = htons(port);
    server.sin_addr.s_addr = htonl(INADDR_ANY);  // asculta pe toate interfetele

    if (bind(sockfd, (struct sockaddr *)&server, sizeof(server)) == -1)
        error("bind");

    if (listen(sockfd, 5) == -1) 
        error("listen");

    // completam multimea de descriptori activi
    FD_ZERO(&actfds); // initial multimea este vida
    FD_SET(sockfd, &actfds); // includem in multime socketul creat

    nfds = sockfd;

    time_t start_time = time(NULL);
    time_t last_weather = 0;
    time_t last_fuel = 0;
    time_t last_sports = 0;
    const int WEATHER_OFFSET = 0;
    const int FUEL_OFFSET = 20;
    const int SPORTS_OFFSET = 40;

    while (true) {
        tv.tv_sec = 1;
        tv.tv_usec = 0;

        // ajustam multimea descriptorilor activi (efectiv utilizati)
        bcopy ((char *)&actfds, (char *)&readfds, sizeof(readfds));
        if (select(nfds + 1, &readfds, NULL, NULL, &tv) < 0)
            error("select");
        // vedem daca e pregatit socketul pt a accepta clientii
        if (FD_ISSET(sockfd, &readfds)) {
            socklen_t len = sizeof(from);
            bzero(&from, sizeof(from));
            // a venit un client, acceptam conexiunea
            if ((client = accept(sockfd, (struct sockaddr *)&from, &len)) < 0)
                error("accept");
            // ajustam valoarea maximului
            if (nfds < client)
                nfds = client;
            // includem in lista de descriptori activi si acest socket
            FD_SET(client, &actfds);
            // initializeaza starea clientului
            st[client].speed = 0;
            st[client].street_id = 0;
            st[client].sub_weather = 0;
            st[client].sub_fuel = 0;
            st[client].sub_sports = 0;
            st[client].user_id = -1;
            st[client].authStage = MENU;
            printf("[Server] S-a conectat clientul cu descriptorul %d, de la adresa %s...\n", client, conv_addr(from));

            const char* welcomeMessage = "Bine ai venit!\n"
                                        "  1) Conecteaza-te (scrie 'login <username> <parola>')\n"
                                        "  2) Creeaza un cont (scrie 'register <username> <parola>')\n"
                                        "  3) Continua ca guest (scrie 'guest')\n";
            send(client, welcomeMessage, strlen(welcomeMessage), 0);

            fflush(stdout);
        }
        // parcurgem multimea de descriptori si vedem daca e pregatit vreun socker client pt a trimite rasp
        for (int fd = 0; fd <= nfds; ++fd) {
            if (fd != sockfd && FD_ISSET (fd, &readfds)) {
	            if (handle_command(fd, &actfds, &nfds, sockfd)) {
                    printf("[Server] S-a deconectat clientul cu descriptorul %d...\n", fd);
                    fflush(stdout);
                    close(fd); // inchidem conexiunea cu clientul 
                    FD_CLR(fd, &actfds); // scoatem si din multime
		        }
	        }
	    }
        time_t now = time(NULL);
        int phase = (int)((now - start_time) % 60);

        if (phase == WEATHER_OFFSET && (now - last_weather) >= 60) {
            last_weather = now;
            broadcast_weather_to_subscribers(&actfds, &nfds, sockfd);
        }
        if (phase == FUEL_OFFSET && (now - last_fuel) >= 60) {
            last_fuel = now;
            broadcast_fuel_to_subscribers(&actfds, &nfds, sockfd);
        }
        if (phase == SPORTS_OFFSET && (now - last_sports) >= 60) {
            last_sports = now;
            broadcast_sports_to_subscribers(&actfds, &nfds, sockfd);
        }
    }
    sqlite3_close(db_traffic);
    sqlite3_close(db_users);
}