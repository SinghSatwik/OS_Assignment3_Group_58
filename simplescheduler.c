#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <signal.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <semaphore.h>
#include <fcntl.h>
#include <time.h>

#define SHM_NAME "/processtable_shm"

typedef struct {
    char command[1024];
    pid_t pid;
    unsigned int time_running_q;
    unsigned int time_ready_q;
    int state;
} Process;

typedef struct {
    Process table[256];
    int count;
    sem_t sem;
} SharedProcessTable;

SharedProcessTable* processtable;
int shm_fd;
int ncpu, tslice;
int running = 0;
volatile sig_atomic_t stop_scheduler = 0;

static void my_handler(int signal){
    if (signal == SIGINT) {
        printf("\nScheduler received SIGINT - Completing remaining processses & exiting\n");
        fflush(stdout);
        stop_scheduler = 1;
    }
}

void setup() {
    shm_fd = shm_open(SHM_NAME, O_RDWR, 0666);
    if (shm_fd == -1) {
        perror("shm_open failed");
        exit(1);
    }
    processtable = mmap(NULL, sizeof(SharedProcessTable), PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (processtable == MAP_FAILED) {
        perror("mmap failed");
        exit(1);
    }
}

void cleanup() {
    munmap(processtable, sizeof(SharedProcessTable));
    close(shm_fd);
}

int main(int argc, char** argv) {
    struct sigaction sa;
    int current_idx;
    int scheduled_count;
    int finished_count;
    int check_idx;
    int i;
    int res;
    int sched_idx[256];   /* indices scheduled in the current quantum */
    int nsched;

    if (argc != 3) {
        fprintf(stderr, "Usage: %s <ncpu> <tslice>\n", argv[0]);
        exit(1);
    }

    ncpu = atoi(argv[1]);
    tslice = atoi(argv[2]);

    if (ncpu < 1 || tslice < 1) {
        fprintf(stderr, "ncpu and tslice must be positive integers.\n");
        exit(1);
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = my_handler;
    res = sigaction(SIGINT, &sa, NULL);
    if (res < 0) {
        perror("sigaction failed");
        exit(1);
    }

    setup();

    current_idx = 0;

    while (1) {
        sem_wait(&processtable->sem);

        running = 0;
        scheduled_count = 0;
        nsched = 0;
        for (i = 0; i < processtable->count && running < ncpu; i++) {
            check_idx = (current_idx + i) % processtable->count;

            if (processtable->table[check_idx].state == 0) {
                kill(processtable->table[check_idx].pid, SIGCONT);
                processtable->table[check_idx].state = 1;
                sched_idx[nsched++] = check_idx;
                running = running + 1;
                scheduled_count = scheduled_count + 1;
            }
        }

        if (processtable->count > 0) {
            current_idx = (current_idx + scheduled_count) % processtable->count;
        } else {
            current_idx = 0;
        }

        for (i = 0; i < processtable->count; i++) {
            if (processtable->table[i].state == 0) {
                processtable->table[i].time_ready_q = processtable->table[i].time_ready_q + 1;
            }
        }

        sem_post(&processtable->sem);
        usleep(tslice * 1000);
        sem_wait(&processtable->sem);

        for (i = 0; i < nsched; i++) {
            int idx = sched_idx[i];
            if (processtable->table[idx].state == 1) {
                /* still alive after its quantum: stop it */
                kill(processtable->table[idx].pid, SIGSTOP);
                processtable->table[idx].state = 0;
            }
            /* ran this quantum (finished or stopped): count 1 x TSLICE */
            processtable->table[idx].time_running_q = processtable->table[idx].time_running_q + 1;
        }

        finished_count = 0;
        for (i = 0; i < processtable->count; i++) {
            if (processtable->table[i].state == 2) {
                finished_count = finished_count + 1;
            }
        }
        if (finished_count == processtable->count && stop_scheduler == 1) {
            sem_post(&processtable->sem);
            break;
        }
        sem_post(&processtable->sem);
    }
    cleanup();
    return 0;
}
