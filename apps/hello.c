/* The smallest app: a command with arguments. Try: hello, hello MeoOS */
#include "c3os.h"

APP(hello, "[name]", "example: print a greeting")
{
    printf("Hello, %s!\n", argc > 1 ? argv[1] : "world");
    return 0;
}
