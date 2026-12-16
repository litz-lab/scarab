/* Copyright 2020 HPS/SAFARI Research Groups
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/***************************************************************************************
 * File         : prefetcher/pref_imp.h
 * Description  : Indirect Memory Prefetcher (Yu et al., MICRO 2015): A[B[i]], A[B[C[i]]], ...
 ***************************************************************************************/
#ifndef __PREF_IMP_H__
#define __PREF_IMP_H__

#include "pref_common.h"

void pref_imp_init(HWP* hwp);

/* TRUE if this prefetcher id is IMP (for per-prefetcher stats) */
Flag pref_imp_is(uns8 prefetcher_id);

/* dl0_access_func (pref_table.def): every demand load, hit or miss */
void pref_imp_dl0_access(uns8 proc_id, Addr va, uns size, Addr load_PC, Flag hit, uns64 ld_val);

/* --pref_imp_oracle: TRUE if IMP prefetched the line of va (the dcache then treats it as a hit) */
Flag pref_imp_oracle_hit(uns8 proc_id, Addr va);

#endif /* __PREF_IMP_H__ */
