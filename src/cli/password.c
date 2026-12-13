#include "cli/password.h"

#include "core/util.h"
#include "net/password.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#define isatty _isatty
#define fileno _fileno
#else
#include <termios.h>
#include <unistd.h>
#endif

/**
 * Switches whether what is typed shows on the screen.
 * @param on  whether it does
 */
static void show_typing(int on) {
#ifdef _WIN32
    DWORD  mode   = 0;
    HANDLE handle = GetStdHandle(STD_INPUT_HANDLE);
    if (GetConsoleMode(handle, &mode)) {
        SetConsoleMode(handle, on ? mode | ENABLE_ECHO_INPUT : mode & ~(DWORD)ENABLE_ECHO_INPUT);
    }
#else
    struct termios t;
    if (tcgetattr(STDIN_FILENO, &t) == 0) {
        t.c_lflag = on ? t.c_lflag | ECHO : t.c_lflag & ~(tcflag_t)ECHO;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);
    }
#endif
}

/**
 * Asks for a password. Exits if there is none, or if it is not acceptable.
 * @param question  what to ask; nothing is asked if it does not come from a
 *                  keyboard
 * @param out       set to the password
 */
static void ask(const char *question, char out[AT_PASSWORD_MAX + 2]) {
    /* Ask only someone at a keyboard, and hide what they type. */
    int keyboard = isatty(fileno(stdin));
    if (keyboard) {
        printf("%s", question);
        fflush(stdout);
        show_typing(0);
    }

    const char *got = fgets(out, AT_PASSWORD_MAX + 2, stdin);
    if (keyboard) {
        show_typing(1);
        printf("\n");
    }
    if (!got) {
        at_die("no password was given");
    }

    size_t len = strcspn(out, "\r\n");
    if (len > AT_PASSWORD_MAX) {
        at_die("that is too long for a password");
    }
    out[len] = '\0';
}

/**
 * Asks for a new password, and scrambles it: what was typed goes nowhere.
 * @return  the result, to be freed
 */
char *at_ask_password(void) {
    char password[AT_PASSWORD_MAX + 2], again[AT_PASSWORD_MAX + 2];
    ask("New password for the web page (it will not show): ", password);
    if (strlen(password) < AT_PASSWORD_MIN) {
        at_die("a password needs at least %d characters; several words make a good one", AT_PASSWORD_MIN);
    }
    if (isatty(fileno(stdin))) {
        ask("The same once more: ", again);
        if (strcmp(password, again) != 0) {
            at_die("those are not the same");
        }
    }

    char *hash = at_xcalloc(1, AT_PASSWORD_HASH);
    if (!at_password_hash(password, hash)) {
        at_die("cannot scramble the password");
    }
    return hash;
}
