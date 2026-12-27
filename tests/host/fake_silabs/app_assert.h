#ifndef OD_TEST_FAKE_SILABS_APP_ASSERT_H
#define OD_TEST_FAKE_SILABS_APP_ASSERT_H

#include <assert.h>
#include "sl_status.h"

#define app_assert_status(status) assert((status) == SL_STATUS_OK)

#endif
