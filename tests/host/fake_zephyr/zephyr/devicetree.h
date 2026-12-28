/* zephyr/devicetree.h -- host stand-in: /zephyr,user has the ADC's io-channels. */
#ifndef OD_TEST_FAKE_ZEPHYR_DEVICETREE_H
#define OD_TEST_FAKE_ZEPHYR_DEVICETREE_H

#define DT_PATH(node) 0
#define DT_NODE_EXISTS(node) 1
#define DT_NODE_HAS_PROP(node, prop) 1

#endif
