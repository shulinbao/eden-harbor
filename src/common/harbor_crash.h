// SPDX-License-Identifier: GPL-2.0-or-later

// OpenPak-on-Eden port: Harbor's crash-report breadcrumbs (Common::HarborCrash) are not carried
// over. The OpenPak client only uses these two tracing macros, so they are stubbed to no-ops.

#pragma once

#define HARBOR_CRUMB(what) ((void)0)
#define HARBOR_CRUMB_ONCE(what) ((void)0)
