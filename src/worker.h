/* worker.h - the worker: runs jobs for the server and enforces their limits.
 * Owner: Kiryl 
 *
 *   ./worker <host> <port> [K]        K = jobs at once, 1 to 64, default 1
 *
 * One process, one thread, one poll() loop ("one operator, many phones"). 
 * The loop watches:
 *   - the server connection   (RUN and CANCEL can arrive at any time),
 *   - one pipe per running job 
 *   - a self-pipe that the SIGCHLD / SIGTERM handlers write one byte to,
 * and wakes up on its own when the nearest job timeout is due.
 */

#ifndef WORKER_H    /* protection against multi header incldue*/
#define WORKER_H

#include <sys/types.h>

#define WORKER_MAX_K 64      /* protocol: K is 1 to 64 */
#define WORKER_LINE 4096    /* protocol: max buffer size */
#define WORKER_MAX_OUTPUT 65536   /* protocol: output kept per job (64 KiB) */
#define WORKER_ID_LEN 32      /* protocol: id is at most 31 bytes       */

/* Why the worker killed a job. WHY_NONE: it did not (the job ended by
 * itself, or somebody else killed it). */
typedef enum {
    WHY_NONE,
    WHY_TIMEOUT,     /* the job's timer fired -> TIMEOUT 0   */
    WHY_CANCEL,      /* the server sent CANCEL <id> -> CANCELLED 0 */
    WHY_SHUTDOWN     /* the worker got SIGTERM / SIGINT -> SIGNAL 9    */
} why_t;

/* Start one job. Forks; the child becomes the leader of its own process
 * group (pgid == pid), sends stdout and stderr into a new pipe, reads
 * stdin from /dev/null and execs /bin/sh -c cmd.
 * On success returns the child's pid and puts the pipe's read end in
 * *out_fd. Returns -1 if pipe or fork failed. */
pid_t run_job(const char *cmd, int *out_fd);

/* Turn a waitpid status plus the reason we killed it into the REPORT
 * result word ("DONE", "TIMEOUT", "SIGNAL", "CANCELLED") and *code. */
const char *job_result(int status, why_t why, int *code);

/* Run the worker on an already connected socket: send HELLO k, then serve
 * RUN / CANCEL until the server goes away or SIGTERM arrives.
 * Returns the exit code for main(): 0 after SIGTERM, 1 when the server
 * closed the connection or broke the protocol. */
int worker_loop(int sock, int k);

#endif
