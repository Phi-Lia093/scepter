/* clear - clear the terminal */
#include "stdio.h"
#include "unistd.h"

int main(void)
{
    write(STDOUT_FILENO, "\033[2J\033[H", 7);
    return 0;
}
