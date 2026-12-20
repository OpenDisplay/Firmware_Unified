#ifndef OD_TEST_FAKE_SILABS_CORE_H
#define OD_TEST_FAKE_SILABS_CORE_H

/* The fixture dispatches timer callbacks between superloop passes. */
#define CORE_DECLARE_IRQ_STATE
#define CORE_ENTER_CRITICAL() ((void)0)
#define CORE_EXIT_CRITICAL() ((void)0)

#endif
