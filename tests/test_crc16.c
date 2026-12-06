#include <stdio.h>
#include "crc16.h"
int main(void) {
    const uint8_t test_data[] = {0x31, 0x32, 0x33, 0x34, 0x35,0x36,0x37,0x38,0x39}; // "123456789"
    size_t len = sizeof(test_data) / sizeof(test_data[0]);
    uint16_t crc = crc16_ccitt_false(test_data, len);
    printf("CRC16-CCITT-FALSE of '123456789' is: 0x%04X\n", crc);
    const uint8_t sample[] = {
    0x01, 0x01, 0x05, 0x00, 0x06,
    0x2E, 0xE0, 0x05, 0xDC, 0x01, 0x6D
};
    len = sizeof(sample) / sizeof(sample[0]);
    crc = crc16_ccitt_false(sample, len);
    printf("CRC16-CCITT-FALSE of sample data is: 0x%04X\n", crc);
    return 0;
}