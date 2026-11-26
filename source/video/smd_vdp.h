/*
 * Snepulator
 * Sega Mega Drive VDP header
 */

#define SMD_VDP_VRAM_SIZE SIZE_64K

#define ADDRESS_CODE_DMA 0x20

typedef struct SMD_VDP_Pattern_t {
    /* TODO: 8 lines is not accurate for interlaced mode */
    uint32_t line [8];
} SMD_VDP_Pattern;

/* Name Table format - Assumes data has been converted to host-endian. */
typedef union SMD_VDP_Name_Table_Entry_u {
    uint16_t data;
    struct {
        uint16_t pattern:11;
        uint16_t h_flip:1;
        uint16_t v_flip:1;
        uint16_t palette:2;
        uint16_t priority:1;
    };
} SMD_VDP_Name_Table_Entry;

/* Sprite Attribute Table format - Assumes data has been converted to host-endian. */
typedef union SMD_VDP_Sprite_Table_Entry_u {
    uint16_t data [4];
    struct {
        uint16_t y:10;
        uint16_t unused_word0:6;
        uint16_t link:7;
        uint16_t unused_word1_low:1;
        uint16_t height:2;
        uint16_t width:2;
        uint16_t unused_word1_high:4;
        uint16_t pattern:11;
        uint16_t h_flip:1;
        uint16_t v_flip:1;
        uint16_t palette:2;
        uint16_t priority:1;
        uint16_t x:10;
        uint16_t unused_word3:6;
    };

} SMD_VDP_Sprite_Table_Entry;


typedef struct SMD_VDP_State_s {

    uint16_t line;
    uint16_t address;
    uint8_t code;
    bool second_half_pending;
    bool fill_pending;
    uint8_t line_interrupt_counter;
    uint8_t interrupt;              /* Contains the highest priority pending interrupt */
    bool z80_interrupt;             /* Interrupt for the z80 */
    bool odd_field;                 /* Indicates the current field is an odd field (interlacing) */

    /* TODO: A method of listing configured features that are not yet implemented */
    /* TODO: Consider naming - "mode_4" the register vs mode 4 the SMS video mode may be confusing. */
    union {
        uint8_t regs [24];
#pragma pack (1)
        struct {
            /* Mode 1 */
            uint8_t mode_1_display_disable:1;
            uint8_t mode_1_counter_latch_en:1;
            uint8_t mode_1_cram_mask:1;
            uint8_t mode_1_unused_3:1;
            uint8_t mode_1_horizontal_int_en:1;
            uint8_t mode_1_unused_7_5:3;

            /* Mode 2 */
            uint8_t mode_2_unused_2_0:3;
            uint8_t mode_2_v30:1;
            uint8_t mode_2_dma_en:1;
            uint8_t mode_2_vertical_int_en:1;
            uint8_t mode_2_blank:1;
            uint8_t mode_2_unused_7:1;

            uint8_t plane_a_name_table_base;
            uint8_t window_name_table_base;
            uint8_t plane_b_name_table_base;
            uint8_t sprite_table_base;
            uint8_t unused_6; /* 128 KB only */
            uint8_t backdrop_colour;
            uint8_t unused_8; /* SMS H-Scroll */
            uint8_t unused_9; /* SMS V-Scroll */
            uint8_t line_counter_reset;
            uint8_t mode_3;
            union {
                uint8_t mode_4;
                struct {
                    uint8_t mode_4_rs_1:1;
                    uint8_t mode_4_interlace:2;
                    uint8_t mode_4_shadow_and_hilight:1;
                    uint8_t mode_4_unused_6_4:3;
                    uint8_t mode_4_rs_0:1;
                };
            };
            uint8_t h_scroll_data_base;
            uint8_t unused_e; /* 128 KB only */
            uint8_t auto_increment;
            uint8_t plane_size;
            uint8_t window_h_pos;
            uint8_t window_v_pos:5;
            uint8_t window_v_unused_5_6:2;
            uint8_t window_v_down:1;
            uint16_t dma_length;
            union {
                struct {
                    uint32_t dma_source:23;
                };
                struct {
                    uint32_t unused_22:22;
                    uint32_t dma_operation:2;
                };
            };
        };
#pragma pack ()
    };

    uint8_t vram [SMD_VDP_VRAM_SIZE];
    uint_pixel_t cram [64];
    uint16_t vsram [40];

} SMD_VDP_State;

typedef struct SMD_VDP_Context_s {

    void *parent;
    uint16_t (* memory_read_16) (void *, uint32_t);

    SMD_VDP_State state;
    Video_Format format;

    /* Mode data */
    uint32_t screen_width;
    uint32_t screen_width_tiles;
    uint32_t sprites_per_line;
    uint32_t sprites_max;
    uint32_t lines_active;
    uint32_t lines_total;

    /* Video output */
    Video_Frame frame_buffer;
    void (* frame_done) (void *);

} SMD_VDP_Context;

/* Read the VDP status register. */
uint16_t smd_vdp_status_read (SMD_VDP_Context *context, uint64_t cycle_count);

/* Read the VDP HV-counter register. */
uint16_t smd_vdp_hv_counter_read (SMD_VDP_Context *context, uint64_t cycle_count);

/* Write to the VDP control port. */
void smd_vdp_control_write (SMD_VDP_Context *context, uint16_t data);

/* Read from the VDP data port. */
uint16_t smd_vdp_data_read (SMD_VDP_Context *context);

/* Write to the VDP data port. */
void smd_vdp_data_write (SMD_VDP_Context *context, uint16_t data);

/* Check if the VDP is currently requesting an interrupt. */
uint8_t smd_vdp_get_interrupt (SMD_VDP_Context *context);

/* Check if the VDP is currently requesting an interrupt (z80). */
bool smd_vdp_get_z80_interrupt (SMD_VDP_Context *context);

/* Run one scanline on the VDP. */
void smd_vdp_run_one_scanline (SMD_VDP_Context *context);

/* Create an SMD VDP context with power-on defaults. */
SMD_VDP_Context *smd_vdp_init (void *parent,
                               uint16_t (* memory_read_16)  (void *, uint32_t),
                               void (* frame_done) (void *));
