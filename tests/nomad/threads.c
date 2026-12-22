// Control for the Android TSan runtime. No library code or signal handlers.
#include <pthread.h>
#include <stdio.h>

static void *child(void *arg)
{
    puts("child");
    return arg;
}

int main(void)
{
    pthread_t thread;
    puts("start");
    fflush(stdout);
    if (pthread_create(&thread, nullptr, child, nullptr)) return 1;
    if (pthread_join(thread, nullptr)) return 2;
    puts("done");
    return 0;
}
