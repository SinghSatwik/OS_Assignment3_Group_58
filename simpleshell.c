#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <string.h>
#include <time.h>
#include <signal.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <semaphore.h>
#include <fcntl.h>

#define SHM_NAME "/processtable_shm"

typedef struct{
    char command[1024];
    pid_t pid;
    unsigned int time_running_q; // quanta spent on cpu
    unsigned int time_ready_q;   // quanta spent waiting
    int state;                   // 0 = ready, 1 = running, 2 = finished
} Process;

typedef struct{
    Process table[256];
    int count;
    sem_t sem;
} SharedProcessTable;

SharedProcessTable* processtable;
int tslice;
pid_t scheduler_pid = 0;
int shm_fd;
volatile int scheduler_exited = 0;
volatile sig_atomic_t got_sigint = 0;

int length(int n) {
    if (n == 0) return 1;
    int l = 0;
    n = abs(n);
    while (n > 0) {
        n /= 10;
        l++;
    }
    return l;
}

char** read_command(char* command){
    char** args = malloc(sizeof(char*) * 64);
    if (!args) {
        perror("Memory allocation failed");
        exit(1);
    }
    int i = 0;
    for (char* token = strtok(command, " \t\n"); token != NULL && i < 63; token = strtok(NULL, " \t\n")) {
        args[i++] = token;
    }
    args[i] = NULL;
    return args;
}

/* SIGCHLD handler: intentionally empty (async-signal-safe).
   It only exists so that blocking calls get interrupted (EINTR).
   Children are reaped in reap_children(). */
static void my_handler(int signal) {
    (void)signal;
}

/* Ctrl+C: only set a flag; shell_loop then does the normal shutdown
   (waits for all jobs to finish, then prints the table). */
static void sigint_handler(int sig) {
    (void)sig;
    got_sigint = 1;
}

static void reap_children(void) {
    int status;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (pid == scheduler_pid) {
            scheduler_exited = 1;
            continue;
        }
        if (!WIFEXITED(status) && !WIFSIGNALED(status))
            continue;

        sem_wait(&processtable->sem);

        for (int i = 0; i < processtable->count; i++) {
            if (processtable->table[i].pid == pid) {
                processtable->table[i].state = 2;
                break;
            }
        }

        sem_post(&processtable->sem);
    }
}

void submit(char* command) {
    char** args;
    pid_t child;
    pid_t w;
    int status;
    Process* p;

    args = read_command(command);
    if (args == NULL) {
        return;
    }
    if (args[0] == NULL) {
        free(args);
        return;
    }
    if (strcmp(args[0], "submit") == 0) {
        if (args[1] == NULL) {
            printf("Usage: submit ./a.out\n");
            free(args);
            return;
        }
        child = fork();
        if (child < 0) {
            perror("fork failed");
            free(args);
            return;
        }
        if (child == 0) {
            /* own process group: terminal Ctrl+C must not kill the job */
            setpgid(0, 0);
            execvp(args[1], &args[1]);
            perror("exec failed");
            exit(1);
        }

        /* wait until the child stops itself (dummy_main.h) or dies; retry on EINTR */
        do {
            w = waitpid(child, &status, WUNTRACED);
        } while (w == -1 && errno == EINTR);

        if (w == -1) {
            perror("waitpid failed");
            free(args);
            return;
        }
        if (!WIFSTOPPED(status)) {
            /* child exited without stopping, so exec failed: do not add it */
            free(args);
            return;
        }

        sem_wait(&processtable->sem);
        if (processtable->count < 256) {
            p = &(processtable->table[processtable->count]);
            p->pid = child;
            p->time_running_q = 0;
            p->time_ready_q = 0;
            p->state = 0;
            strncpy(p->command, args[1], sizeof(p->command) - 1);
            p->command[sizeof(p->command) - 1] = '\0';
            processtable->count = processtable->count + 1;
            printf("Process added, PID: %d, Name: %s\n", child, args[1]);
        } else {
            printf("Process table full, cannot execute any more processes\n");
        }
        sem_post(&processtable->sem);
    }
    free(args);
    return;
}

void display_info() {
    int c;
    int i;
    int wait_time;
    int completion_time;
    int w;
    int ct;
    int l;
    Process p;

    c = length(processtable->count);
    if (c > 3) {
        printf("%*s", c - 3, " ");
    }
    printf("PID   Wait time(ms)   Completion Time(ms)   Command\n");
    for (i = 0; i < processtable->count; i++) {
        p = processtable->table[i];

        if (p.state == 2) {
            wait_time = p.time_ready_q * tslice;
            completion_time = (p.time_running_q + p.time_ready_q) * tslice;

            w = length(wait_time);
            ct = length(completion_time);
            l = length(p.pid);

            if (l < 3 && c < 3) {
                printf("%*s", 3 - l, " ");
            } else {
                if (c > 3) {
                    printf("%*s", c - l, " ");
                }
            }
            printf("%d", p.pid);
            if (w <= 13) {
                printf("%*s", 13 - w, " ");
            }
            printf("   %d", wait_time);
            if (ct <= 19) {
                printf("%*s", 19 - ct, " ");
            }
            printf("   %d", completion_time);
            printf("   %s\n", p.command);
        }
    }
}

void setup_shm_sem() {
    int res;
    shm_fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
    if (shm_fd < 0) {
        perror("shm_open failed");
        exit(1);
    }
    res = ftruncate(shm_fd, sizeof(SharedProcessTable));
    if (res == -1) {
        perror("ftruncate failed");
        exit(1);
    }
    processtable = (SharedProcessTable*) mmap(NULL, sizeof(SharedProcessTable), PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (processtable == MAP_FAILED) {
        perror("mmap failed");
        exit(1);
    }
    processtable->count = 0;
    res = sem_init(&processtable->sem, 1, 1);
    if (res == -1) {
        perror("sem_init failed");
        exit(1);
    }
}

void cleanup() {
    sem_destroy(&processtable->sem);
    munmap(processtable, sizeof(SharedProcessTable));
    close(shm_fd);
    shm_unlink(SHM_NAME);
}

void shell_loop() {
    char* command;
    int res;
    int show_prompt = 1;
    while (1) {
        if (show_prompt) {
            printf("OS_Group58:~$ ");
            fflush(stdout);
        }
        show_prompt = 1;
        command = (char*)malloc(1024 * sizeof(char));
        if (command == NULL) {
            perror("malloc failed");
            exit(1);
        }

        if (got_sigint) {
            /* Ctrl+C: behave like a normal termination */
            strcpy(command, "exit\n");
            printf("\n");
        } else if (fgets(command, 1024, stdin) == NULL) {
            if (got_sigint || feof(stdin)) {
                /* Ctrl+C or EOF (Ctrl+D): terminate */
                strcpy(command, "exit\n");
                printf("\n");
            } else {
                /* interrupted by SIGCHLD (EINTR): reap, do not reprint the prompt */
                clearerr(stdin);
                reap_children();
                show_prompt = 0;
                free(command);
                continue;
            }
        }

        reap_children();
        res = strcmp(command, "exit\n");
        if (res == 0) {
            kill(scheduler_pid, SIGINT);
            /* keep reaping jobs until the scheduler itself exits */
            while (!scheduler_exited) {
                reap_children();
                if (!scheduler_exited) {
                    usleep(50 * 1000);
                }
            }
            reap_children();
            display_info();
            free(command);
            break;
        } else {
            submit(command);
        }
        free(command);
    }
}

int main(int argc, char** argv) {
    int ncpu;
    struct sigaction sa;
    struct sigaction sa_int;
    char ncpu_str[16];
    char tslice_str[16];
    char* scheduler_args[4];
    int res;

    if (argc != 3) {
        fprintf(stderr, "Usage: ./SimpleShell ncpu tslice\n");
        exit(1);
    }
    ncpu = atoi(argv[1]);
    tslice = atoi(argv[2]);
    if (ncpu < 1 || tslice < 1) {
        fprintf(stderr, "Non-positive ncpu or tslice\n");
        exit(1);
    }
    setup_shm_sem();

    /* SIGCHLD: no SA_RESTART, so blocking calls return EINTR */
    memset(&sa, 0, sizeof(sa));
    sa.sa_flags = 0;
    sa.sa_handler = my_handler;
    sigemptyset(&sa.sa_mask);
    res = sigaction(SIGCHLD, &sa, NULL);
    if (res < 0) {
        perror("sigaction failed");
        exit(1);
    }

    /* SIGINT (Ctrl+C): graceful shutdown, no SA_RESTART so fgets is interrupted */
    memset(&sa_int, 0, sizeof(sa_int));
    sa_int.sa_flags = 0;
    sa_int.sa_handler = sigint_handler;
    sigemptyset(&sa_int.sa_mask);
    if (sigaction(SIGINT, &sa_int, NULL) < 0) {
        perror("sigaction SIGINT failed");
        exit(1);
    }

    scheduler_pid = fork();

    if (scheduler_pid == 0) {
        sprintf(ncpu_str, "%d", ncpu);
        sprintf(tslice_str, "%d", tslice);

        scheduler_args[0] = "./simplescheduler";
        scheduler_args[1] = ncpu_str;
        scheduler_args[2] = tslice_str;
        scheduler_args[3] = NULL;

        setpgid(0, 0);
        execvp(scheduler_args[0], scheduler_args);
        perror("execvp for scheduler failed");
        exit(1);
    }

    if (scheduler_pid < 0) {
        perror("fork for scheduler failed");
        exit(1);
    }
    shell_loop();
    cleanup();
    return 0;
}
