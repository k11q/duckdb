// Holds a file as another program with DuckDB would, until it is killed. See check.sh.
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv) {
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    int fd = argc == 2 ? open(argv[1], O_RDWR | O_CREAT, 0600) : -1;
    if (fd < 0 || fcntl(fd, F_SETLK, &lock) != 0) { perror("hold"); return 1; }
    puts("held");
    fflush(stdout);
    pause();
}
