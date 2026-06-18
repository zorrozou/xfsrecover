/* SPDX-License-Identifier: LGPL-2.1
 *
 * Build shim: redirect <xfs/linux.h> to the bundled platform header so the
 * tree builds standalone (no system xfslibs-dev required).  See R2. */
#ifndef __XFS_SHIM_LINUX_H__
#define __XFS_SHIM_LINUX_H__
#include "../linux.h"
#endif
