#include <X11/Xlib.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    char buffer[128];
    for (int code = BadRequest; code <= BadImplementation; ++code) {
        if (XGetErrorText(NULL, code, buffer, sizeof(buffer)) != 0 ||
            strncmp(buffer, "Bad", 3) != 0 || strchr(buffer, '%') ||
            strchr(buffer, '\n')) {
            fprintf(stderr, "invalid text for core error %d: %s\n", code,
                    buffer);
            return 1;
        }
    }
    XGetErrorText(NULL, BadWindow, buffer, sizeof(buffer));
    if (strcmp(buffer, "BadWindow (invalid Window parameter)"))
        return 1;
    XGetErrorText(NULL, 200, buffer, sizeof(buffer));
    if (strcmp(buffer, "X error 200"))
        return 1;
    memset(buffer, 'x', sizeof(buffer));
    XGetErrorText(NULL, BadWindow, buffer, 2);
    if (buffer[0] != 'B' || buffer[1] != '\0' || buffer[2] != 'x')
        return 1;
    XGetErrorText(NULL, BadWindow, buffer, 0);
    XGetErrorText(NULL, BadWindow, NULL, 2);
    if (buffer[0] != 'B' || buffer[1] != '\0' || buffer[2] != 'x')
        return 1;
    puts("test-error-text: ok");
    return 0;
}
