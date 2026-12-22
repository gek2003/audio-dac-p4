#pragma once
/* Конструкторы текстовых кадров протокола Xiaozhi v1. Результат — malloc, освобождает вызывающий. */
char *xz_proto_hello(void);
char *xz_proto_listen(const char *state, const char *mode);
char *xz_proto_tts(const char *state);
