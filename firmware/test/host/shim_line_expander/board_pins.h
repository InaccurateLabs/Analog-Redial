#define BOARD_EXP_I2C_ADDR 0x38
#define BOARD_EXP_BIT_FR   0
#define BOARD_EXP_BIT_RM   1
#define BOARD_EXP_BIT_SHK  2
#define BOARD_EXP_BIT_PD   3
#ifdef TEST_V7      /* v7: line 0's PD on P4, J10's pins P5-P7 */
#define BOARD_EXP_BIT_LINE0_PD 4
#define BOARD_EXP_BIT_SPARE0 5
#define BOARD_EXP_SPARE_N  3
#else
#define BOARD_EXP_BIT_SPARE0 4
#define BOARD_EXP_SPARE_N  4
#endif
