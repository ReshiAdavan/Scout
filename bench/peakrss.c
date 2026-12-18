/* peakrss OUTFILE command [args...]
   Runs the command and writes its peak RSS in bytes and its wall time in seconds, from fork to
   reap, to OUTFILE, so the helper's own start-up is not timed. Exits with the command's status.
   Linux carries the parent's high-water mark across exec, so wait4 straight from Python reports
   Python's RSS (tens of MiB) for every child. This helper is small and forks a fresh child, so
   the number belongs to the command alone. */
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: peakrss OUTFILE command [args...]\n"); return 125; }
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 125; }
    if (pid == 0) { execvp(argv[2], argv + 2); perror(argv[2]); _exit(127); }
    int status = 0; struct rusage usage;
    if (wait4(pid, &status, 0, &usage) < 0) { perror("wait4"); return 125; }
    clock_gettime(CLOCK_MONOTONIC, &end);
    double seconds = (double)(end.tv_sec - start.tv_sec) + (double)(end.tv_nsec - start.tv_nsec) / 1e9;
#ifdef __APPLE__
    long long bytes = (long long)usage.ru_maxrss;
#else
    long long bytes = (long long)usage.ru_maxrss * 1024;
#endif
    FILE *out = fopen(argv[1], "w");
    if (!out || fprintf(out, "%lld %.9f\n", bytes, seconds) < 0 || fclose(out) != 0) { perror(argv[1]); return 125; }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
