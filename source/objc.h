/**
 * @file objc.h
 * @brief Objective-C selector dispatch runtime and on-screen keyboard IME bridge.
 */
#pragma once
#include <stdint.h>

void objc_init(void);
void objc_init_image(void);
int objc_ui_application_main(int argc, char *argv[], void *principal, void *delegate);
void ime_poll(void);
int ime_active(void);
