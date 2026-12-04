// Copyright 2026 Beken
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/*
 * Platform adapter for the TrustEngine driver.
 *
 * The driver is shipped with pal_heap.c / pal_log.c / pal_time.c which rely
 * on the PSA/TF-M runtime. That runtime is not available when mbedtls is
 * disabled, so this component provides the required psa_* and pal_* symbols
 * on top of the Beken OS and UART APIs.
 */

#include <stdarg.h>
#include <stdio.h>

#include <os/mem.h>
#include <components/system.h>
#include <bk_misc.h>

#include "bk_uart.h"
#include "pal_heap.h"

#define BK_GCM_LOG_BUF_SIZE   (128)

void *pal_malloc(size_t size)
{
	return os_zalloc(size);
}

void pal_free(void *ptr)
{
	os_free(ptr);
}

int psa_vprintf(const char *format, va_list vargs)
{
	char string[BK_GCM_LOG_BUF_SIZE] = {0};
	int len;

	len = vsnprintf(string, sizeof(string) - 1, format, vargs);
	string[sizeof(string) - 1] = 0;

	uart_write_string(bk_get_printf_port(), string);

	return len;
}

void psa_udelay(uint32_t us)
{
	bk_delay_us(us);
}
