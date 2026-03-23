#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define PORT 8080
#define WORKERS 4
#define MAX_EVENTS 64
#define BUF_SIZE 4096
#define DOCUMENT_ROOT "."
#define LOG_FILE "./server.log"
#define MAX_FILE_SIZE (128 * 1024 * 1024)

typedef struct {
    int fd;              
    int file_fd;         
    off_t file_size;     
    off_t sent_bytes;   
    struct sockaddr_in addr; 
    char method[8];     
    char path[1024];   
} client_context_t;

int set_nonblock(int fd) 
{
    int flags = fcntl(fd, F_GETFL, 0);
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void log_event(const char *ip, const char *method, const char *path, int code, off_t size) 
{
    FILE *f = fopen(LOG_FILE, "a");
    if (!f) return;

    time_t t = time(NULL);
    struct tm *tm = localtime(&t);

    fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d %s %s %s %d %ld\n",
            tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
            tm->tm_hour, tm->tm_min, tm->tm_sec,
            ip, method, path, code, (long)size);

    fclose(f);
}

const char *mime_type(const char *path) 
{
    if (strstr(path, ".html")) return "text/html";
    if (strstr(path, ".css"))  return "text/css";
    if (strstr(path, ".png"))  return "image/png";
    return "application/octet-stream";
}

void send_error(int fd, int code, const char *msg) 
{
    char buf[256];
    const char *status_msg = "";
    
    switch(code) {
        case 403: status_msg = "Forbidden"; break;
        case 404: status_msg = "Not Found"; break;
        case 405: status_msg = "Method Not Allowed"; break;
        case 500: status_msg = "Internal Server Error"; break;
        default: status_msg = "OK"; break;
    }
    
    int len = snprintf(buf, sizeof(buf),
        "HTTP/1.1 %d %s\r\n"
        "Content-Length: 0\r\n"
        "Connection: close\r\n\r\n",
        code, status_msg);
    
    write(fd, buf, len);
}

client_context_t* create_client_context(int fd, struct sockaddr_in *addr) 
{
    client_context_t *ctx = malloc(sizeof(client_context_t));
    if (!ctx) return NULL;
    
    memset(ctx, 0, sizeof(client_context_t));
    ctx->fd = fd;
    ctx->file_fd = -1;
    ctx->file_size = 0;
    ctx->sent_bytes = 0;
    ctx->addr = *addr;
    
    return ctx;
}

void destroy_client_context(client_context_t *ctx) 
{
    if (!ctx) return;
    
    if (ctx->file_fd >= 0)
        close(ctx->file_fd);
    
    free(ctx);
}

int process_http_request(client_context_t *ctx) 
{
    char buf[BUF_SIZE];
    char url[1024];
    char real_path[2048];
    char resolved_path[2048];
    char doc_root_full[2048];
    struct stat st;

    int n = read(ctx->fd, buf, sizeof(buf) - 1);
    if (n <= 0) return -1;
    buf[n] = 0;

    if (sscanf(buf, "%7s %1023s", ctx->method, url) != 2)
        return -1;
    
    strncpy(ctx->path, url, sizeof(ctx->path) - 1);
    ctx->path[sizeof(ctx->path) - 1] = '\0';
    char *query_start = strchr(ctx->path, '?');
    if (query_start) *query_start = '\0';

    if (!(strcmp(ctx->method, "GET") == 0 || strcmp(ctx->method, "HEAD") == 0)) 
    {
        send_error(ctx->fd, 405, "Method Not Allowed");
        return -1;
    }

    snprintf(real_path, sizeof(real_path), "%s%s%s", DOCUMENT_ROOT, 
             strcmp(ctx->path, "/") == 0 ? "/www/index.html" : "",
             strcmp(ctx->path, "/") != 0 ? ctx->path : "");

    if (stat(real_path, &st) < 0 || S_ISDIR(st.st_mode) || !S_ISREG(st.st_mode) || st.st_size > MAX_FILE_SIZE) 
    {            
        int error_code = (stat(real_path, &st) < 0) ? 404 : 403;
        send_error(ctx->fd, error_code, 
                   stat(real_path, &st) < 0 ? "Not Found" : "Forbidden");
        return -1;
    }

    if (realpath(real_path, resolved_path) == NULL ||
        realpath(DOCUMENT_ROOT, doc_root_full) == NULL) 
    {
        int error_code = (realpath(real_path, resolved_path) == NULL) ? 403 : 500;
        send_error(ctx->fd, error_code, 
                   (realpath(real_path, resolved_path) == NULL) ? 
                   "Forbidden" : "Internal Server Error");
        return -1;
    }

    size_t root_len = strlen(doc_root_full);
    if (strncmp(resolved_path, doc_root_full, root_len) != 0 ||
        (resolved_path[root_len] != '/' && resolved_path[root_len] != '\0')) 
    {
        send_error(ctx->fd, 403, "Forbidden");
        return -1;
    }

    ctx->file_fd = open(real_path, O_RDONLY | O_NONBLOCK);
    if (ctx->file_fd < 0) 
    {
        send_error(ctx->fd, 403, "Forbidden");
        return -1;
    }

    ctx->file_size = st.st_size;
    
    char header[512];
    int hlen = snprintf(header, sizeof(header),
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: %ld\r\n"
        "Content-Type: %s\r\n"
        "Connection: close\r\n\r\n",
        (long)ctx->file_size, mime_type(real_path));

    if (write(ctx->fd, header, hlen) != hlen)
        return -1;

    return strcmp(ctx->method, "HEAD") == 0 ? 0 : 1;
}

int send_data(client_context_t *ctx) 
{
    if (ctx->sent_bytes >= ctx->file_size)
        return 0; 

    off_t offset = ctx->sent_bytes;
    size_t remaining = ctx->file_size - ctx->sent_bytes;
    
    ssize_t sent = sendfile(ctx->fd, ctx->file_fd, &offset, remaining);
    
    if (sent < 0) 
    {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return 1;
        return -1;
    }
    
    ctx->sent_bytes += sent;
    
    if (ctx->sent_bytes >= ctx->file_size)
        return 0;
    
    return 1;
}

void worker_loop(int listen_fd) 
{
    int epfd = epoll_create1(0);
    struct epoll_event ev, events[MAX_EVENTS];
    
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd;
    epoll_ctl(epfd, EPOLL_CTL_ADD, listen_fd, &ev);
    
    while (1) 
    {
        int n = epoll_wait(epfd, events, MAX_EVENTS, -1);
        if (n < 0) 
        {
            if (errno == EINTR) continue;
            perror("epoll_wait");
            break;
        }
        
        for (int i = 0; i < n; i++) 
        {
            int fd = events[i].data.fd;
            
            if (fd == listen_fd) 
            {
                struct sockaddr_in addr;
                socklen_t len = sizeof(addr);
                int cfd = accept(listen_fd, (struct sockaddr *)&addr, &len);
                if (cfd < 0) continue;
                
                set_nonblock(cfd);
                
                client_context_t *ctx = create_client_context(cfd, &addr);
                if (!ctx) 
                {
                    close(cfd);
                    continue;
                }
                
                ev.events = EPOLLIN | EPOLLET;
                ev.data.ptr = ctx;
                epoll_ctl(epfd, EPOLL_CTL_ADD, cfd, &ev);
                
            } 
            else 
            {
                client_context_t *ctx = events[i].data.ptr;
                
                if (events[i].events & EPOLLIN) 
                {
                    int result = process_http_request(ctx);
                    
                    if (result < 0) 
                    {
                        char ip[32];
                        inet_ntop(AF_INET, &ctx->addr.sin_addr, ip, sizeof(ip));
                        log_event(ip, ctx->method, ctx->path, 200, ctx->file_size);
                        
                        epoll_ctl(epfd, EPOLL_CTL_DEL, ctx->fd, NULL);
                        close(ctx->fd);
                        destroy_client_context(ctx);
                    } 
                    else if (result == 1)
                    {
                        ev.events = EPOLLOUT | EPOLLET;
                        ev.data.ptr = ctx;
                        epoll_ctl(epfd, EPOLL_CTL_MOD, ctx->fd, &ev);
                    }
                    
                } 
                else if (events[i].events & EPOLLOUT) 
                {
                    int result = send_data(ctx);
                    
                    if (result == 0) 
                    {
                        char ip[32];
                        inet_ntop(AF_INET, &ctx->addr.sin_addr, ip, sizeof(ip));
                        log_event(ip, ctx->method, ctx->path, 200, ctx->file_size);
                        
                        epoll_ctl(epfd, EPOLL_CTL_DEL, ctx->fd, NULL);
                        close(ctx->fd);
                        destroy_client_context(ctx);
                    } 
                    else if (result < 0) 
                    {
                        epoll_ctl(epfd, EPOLL_CTL_DEL, ctx->fd, NULL);
                        close(ctx->fd);
                        destroy_client_context(ctx);
                    }
                }
                if (events[i].events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) 
                {
                    epoll_ctl(epfd, EPOLL_CTL_DEL, ctx->fd, NULL);
                    close(ctx->fd);
                    destroy_client_context(ctx);
                }
            }
        }
    }
    
    close(epfd);
}

int main() 
{
    signal(SIGPIPE, SIG_IGN);
    
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) 
    {
        perror("socket");
        exit(1);
    }
    
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = INADDR_ANY,
        .sin_port = htons(PORT)
    };
    
    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) 
    {
        perror("bind");
        close(listen_fd);
        exit(1);
    }
    
    if (listen(listen_fd, SOMAXCONN) < 0) 
    {
        perror("listen");
        close(listen_fd);
        exit(1);
    }
    
    set_nonblock(listen_fd);

    for (int i = 0; i < WORKERS; i++) 
    {
        pid_t pid = fork();
        if (pid < 0) 
        {
            perror("fork");
            exit(1);
        } 
        else if (pid == 0) 
        {
            worker_loop(listen_fd);
            exit(0);
        }
    }
    
    while (1) {
        pause();
    }
    
    close(listen_fd);
    return 0;
}