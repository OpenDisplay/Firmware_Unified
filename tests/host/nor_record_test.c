#include "od_check.h"
#include "od_flash_record.h"

int main(void)
{
    const struct FlashConfig low = {
        .instance_number = 2u, .flash_ic_type = OD_FLASH_IC_AUTO, .flags = OD_FLASH_FLAG_ENABLED,
        .mosi_pin = 0u, .sck_pin = 0xFFu, .cs_pin = 9u,
    };
    struct FlashConfig high = low;
    high.instance_number = 0xFFu;
    bool conflict = true;

    CASE("empty and single records");
    CHECK(od_nor_record_select(NULL, 0u, &conflict) == NULL && !conflict);
    CHECK(od_nor_record_select(&high, 1u, NULL) == &high);

    CASE("lowest qualifying instance in either order");
    struct FlashConfig records[] = {high, low};
    CHECK(od_nor_record_select(records, 2u, NULL) == &records[1]);
    records[0] = low;
    records[1] = high;
    CHECK(od_nor_record_select(records, 2u, NULL) == &records[0]);

    CASE("ignored types and flags");
    struct FlashConfig mixed[] = {
        high,
        { .flash_ic_type = OD_FLASH_IC_AUTO, .flags = OD_FLASH_FLAG_CD_EXT_PULL },
        { .flash_ic_type = OD_FLASH_IC_SD_CARD, .flags = OD_FLASH_FLAG_ENABLED },
        { .flash_ic_type = OD_FLASH_IC_SD_CARD, .mosi_pin = 1u, .sck_pin = 2u,
          .cs_pin = 3u, .miso_pin = 4u },
        { .flash_ic_type = 0xFFu, .flags = OD_FLASH_FLAG_ENABLED },
        low,
    };
    CHECK(od_nor_record_select(&mixed[1], 4u, NULL) == NULL);
    CHECK(od_nor_record_select(mixed, 6u, NULL) == &mixed[5]);

    CASE("identical duplicates and byte conflicts at the lowest instance");
    struct FlashConfig ties[] = {low, high, low};
    CHECK(od_nor_record_select(ties, 3u, NULL) == &ties[0]);
    ties[2].reserved[15] = 1u;
    CHECK(od_nor_record_select(ties, 3u, &conflict) == NULL && conflict);
    ties[0] = ties[2];
    ties[2] = low;
    CHECK(od_nor_record_select(ties, 3u, NULL) == NULL);

    CASE("a conflict persists through duplicates but only at the lowest instance");
    ties[1] = low;
    CHECK(od_nor_record_select(ties, 3u, NULL) == NULL);
    ties[0].instance_number = high.instance_number;
    ties[1] = high;
    CHECK(od_nor_record_select(ties, 3u, &conflict) == &ties[2] && !conflict);
    ties[0] = low;
    ties[2] = high;
    ties[2].cs_pin++;
    CHECK(od_nor_record_select(ties, 3u, NULL) == &ties[0]);

    return OD_CHECK_REPORT("NOR record selection");
}
