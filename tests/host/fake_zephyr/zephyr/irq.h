/* zephyr/irq.h -- host stand-in: the interrupt lock the action runner's publishing takes.
 * Depth-counted so a suite can see it balanced. */
#ifndef OD_TEST_FAKE_ZEPHYR_IRQ_H
#define OD_TEST_FAKE_ZEPHYR_IRQ_H

extern int fake_irq_depth;

static inline unsigned int irq_lock(void)
{
    return (unsigned int)fake_irq_depth++;
}

static inline void irq_unlock(unsigned int key)
{
    fake_irq_depth = (int)key;
}

#endif /* OD_TEST_FAKE_ZEPHYR_IRQ_H */
