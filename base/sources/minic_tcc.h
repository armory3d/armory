#pragma once

typedef struct minic_tcc_prog minic_tcc_prog_t;

// fn takes and returns the types of the sig, globals come from minic_register_global()
void              minic_tcc_register(const char *name, const char *sig, void *fn);
void              minic_tcc_register_builtins(void); // Provided by the host, called before the first script
minic_tcc_prog_t *minic_tcc_prepare(char *text, char *name);
void              minic_tcc_run(minic_tcc_prog_t *prog);
void              minic_tcc_release(minic_tcc_prog_t *prog);
void              minic_tcc_eval(char *text, char *name);
