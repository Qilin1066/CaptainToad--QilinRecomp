#include <Python.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    const char *home = getenv("QILIN_PYTHON_HOME");
    if (!home || !*home) {
        fputs("QILIN_PYTHON_HOME must name the installed Python assets.\n", stderr);
        return 2;
    }

    PyConfig config;
    PyConfig_InitIsolatedConfig(&config);
    PyStatus status = PyConfig_SetBytesString(&config, &config.home, home);
    if (!PyStatus_Exception(status))
        status = PyConfig_SetBytesString(&config, &config.program_name, argv[0]);
    if (!PyStatus_Exception(status))
        status = PyConfig_SetBytesArgv(&config, argc, argv);
    if (!PyStatus_Exception(status))
        status = Py_InitializeFromConfig(&config);
    PyConfig_Clear(&config);
    if (PyStatus_Exception(status))
        Py_ExitStatusException(status);
    return Py_RunMain();
}
