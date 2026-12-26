/* The Bluetooth stack's side of nordic_device_name_test.c, in its own object file as in the firmware:
 * --wrap acts on calls between object files. */
const char *bt_get_name(void);
const char *gap_read_name(void);

const char *gap_read_name(void) { return bt_get_name(); }
