/*
 * Snepulator
 * Sega Mega Drive VDP implementation.
 *
 * TODO:
 *  - Horizontal Scrolling (strips-of-8 and invalid)
 *  - Priority
 *  - Window
 *  - Line interrupts
 *  - Hacks (eg, removing sprite limit, disable blanking)
 *  - Hilight & Shadow
 *  - H32 mode, consider adjustment of aspect ratio to keep the image size the same?
 *  - Interlace mode
 *  - Sprite masking (X=0, X=1)
 *  - Sprite collisions
 *  - Improve timing timing for when v-count changes
 *  - For the Hacks menu, an option for tall square-pixel output in interlace mode.
 */

#include <stdio.h>
#include <stdlib.h>

#include "snepulator.h"
#include "util/util.h"
#include "smd_vdp.h"

static uint8_t h_counter_256 [171] = { };
static uint8_t h_counter_320 [211] = { };

static uint16_t v_counter_ntsc_224 [313] = { };
static uint16_t v_counter_pal_224 [313] = { };
static uint16_t v_counter_pal_240 [313] = { };

typedef enum pixel_status_e {
    PIXEL_NONE = 0,
    PIXEL_LOW_PRIORITY,
    PIXEL_HIGH_PRIORITY
} pixel_status;

static const uint16_t v_scroll_none [20] = { };

/*
 * Initialise the h_counter and v_counter tables.
 *
 * TODO: Consider a pre-calculated table like this for SMS.
 */
static void smd_vdp_init_hv_counter (void)
{
    /* H-counter - 256 columns */
    uint32_t table_index = 0;
    for (uint32_t value = 0x00; value <= 0x93; value++) h_counter_256 [table_index++] = value;
    for (uint32_t value = 0xe9; value <= 0xff; value++) h_counter_256 [table_index++] = value;

    /* H-counter - 320 columns */
    table_index = 0;
    for (uint32_t value = 0x00; value <= 0xb6; value++) h_counter_320 [table_index++] = value;
    for (uint32_t value = 0xe4; value <= 0xff; value++) h_counter_320 [table_index++] = value;

    /* NTSC - 224 lines */
    table_index = 0;
    for (uint32_t value = 0x000; value <= 0x0ea; value++) v_counter_ntsc_224 [table_index++] = value;
    for (uint32_t value = 0x1e5; value <= 0x1ff; value++) v_counter_ntsc_224 [table_index++] = value;

    /* PAL - 224 lines */
    table_index = 0;
    for (uint32_t value = 0x000; value <= 0x102; value++) v_counter_pal_224 [table_index++] = value;
    for (uint32_t value = 0x1ca; value <= 0x1ff; value++) v_counter_pal_224 [table_index++] = value;

    /* PAL - 240 lines */
    table_index = 0;
    for (uint32_t value = 0x000; value <= 0x10a; value++) v_counter_pal_240 [table_index++] = value;
    for (uint32_t value = 0x1d2; value <= 0x1ff; value++) v_counter_pal_240 [table_index++] = value;
}


/*
 * Read the VDP status register.
 */
uint16_t smd_vdp_status_read (SMD_VDP_Context *context, uint64_t cycle_count)
{
    uint16_t status_register = 0x3400;
    context->state.second_half_pending = false;

    bool h_blank = false;
    if ((context->state.mode_4 & 0x81) == 0x00)
    {
        /* 256 pixels wide */
        size_t progress = 171 * (cycle_count % 489) / 489;
        h_blank = (progress < 5 || progress > 146);
    }
    else
    {
        /* 320 pixels wide */
        size_t progress = 211 * (cycle_count % 489) / 489;
        h_blank = (progress < 6 || progress > 178);
    }

    /* TODO: VBlank / HBlank bits */
    /* TODO: Bits [8:9] - FIFO status (full / empty) */
    /* TODO: Bit  [ 7 ] - Vertical Interrupt Occurred */
    /* TODO: Bit  [ 6 ] - Sprite Overflow */
    /* TODO: Bit  [ 5 ] - Sprite Collision */
    status_register |= (context->state.odd_field) ? BIT_4 : 0;
    status_register |= (context->state.line >= context->lines_active) ? BIT_3 : 0;
    status_register |= h_blank ? BIT_2 : 0;
    /* TODO: Bit  [ 1 ] - DMA in progress */
    status_register |= (context->format == VIDEO_FORMAT_PAL) ? BIT_0 : 0;

    return status_register;
}


/*
 * Read the VDP HV-counter register.
 */
uint16_t smd_vdp_hv_counter_read (SMD_VDP_Context *context, uint64_t cycle_count)
{

    uint8_t h_counter = 0;
    if ((context->state.mode_4 & 0x81) == 0x00)
    {
        /* 256 pixels wide */
        size_t progress = 171 * (cycle_count % 489) / 489;
        h_counter = h_counter_256 [progress];
    }
    else
    {
        /* 320 pixels wide */
        size_t progress = 211 * (cycle_count % 489) / 489;
        h_counter = h_counter_320 [progress];
    }

    /* TODO: Different v-count behaviour is needed for interlaced mode. */

    uint8_t v_counter = 0;
    if (context->format == VIDEO_FORMAT_NTSC)
    {
        /* Assume 224 active lines, NTSC doesn't do V30 lines properly. */
        v_counter = v_counter_ntsc_224 [context->state.line];;
    }
    else /* PAL */
    {
        if (context->lines_active == 224)
        {
            v_counter = v_counter_pal_224 [context->state.line];;
        }
        else
        {
            v_counter = v_counter_pal_240 [context->state.line];;
        }
    }

    return (v_counter << 8) | h_counter;
}


/*
 * Write to the VDP control port.
 */
void smd_vdp_control_write (SMD_VDP_Context *context, uint16_t data)
{
    /* Second half of address */
    if (context->state.second_half_pending)
    {
        context->state.address &= 0x3fff;
        context->state.address |= data << 14;

        context->state.code &= 0x03;
        context->state.code |= (data & 0xf0) >> 2;

        context->state.second_half_pending = false;

        uint16_t dma_length;
        uint32_t source_address;

        /* Begin DMA */
        if (context->state.mode_2_dma_en && (context->state.code & ADDRESS_CODE_DMA))
        {
            /* TODO: Initial implementation ignores timing */
            switch (context->state.dma_operation)
            {
                case 0x0: /* Memory Transfer */
                case 0x1:
                    switch (context->state.code & 0x07)
                    {
                        case 1: /* VRAM */
                            /* TODO: For VRAM, if source-address bit 0 is set, data may be byte-swapped */
                            dma_length = context->state.dma_length;
                            source_address = context->state.dma_source << 1;
                            do {
                                uint16_t data = context->memory_read_16 (context->parent, source_address);

                                /* TODO: Consider moving any endian-changes into m68k.c
                                 *       to avoid changing twice during dma. */
                                *(uint16_t *) (&context->state.vram [context->state.address]) = util_hton16 (data);

                                source_address += 2;
                                context->state.address += context->state.auto_increment;
                                dma_length--;
                            } while (dma_length > 0);
                            break;

                        case 3: /* CRAM */
                            dma_length = context->state.dma_length;
                            source_address = context->state.dma_source << 1;

                            /* TODO: Does the auto-incremented address used for DMA get written
                             *       back to the address register? */
                            do {
                                uint32_t cram_index = (context->state.address >> 1) & 0x3f;
                                uint16_t data = context->memory_read_16 (context->parent, source_address);

                                context->state.cram [cram_index] = (uint_pixel_t) { .r = ((data >> 1) & 0x07) * 0xff / 7,
                                                                                    .g = ((data >> 5) & 0x07) * 0xff / 7,
                                                                                    .b = ((data >> 9) & 0x07) * 0xff / 7};

                                source_address += 2;
                                context->state.address += context->state.auto_increment;
                                dma_length--;
                            } while (dma_length > 0);
                            break;

                        case 5: /* VSRAM */
                            dma_length = context->state.dma_length;
                            source_address = context->state.dma_source << 1;

                            /* TODO: Does the auto-incremented address used for DMA get written
                             *       back to the address register? */
                            do {
                                uint16_t data = context->memory_read_16 (context->parent, source_address);

                                if ((context->state.address >> 1) < 40)
                                {
                                    context->state.vsram [(context->state.address >> 1)] = data;
                                }
                                else
                                {
                                    break;
                                }

                                source_address += 2;
                                context->state.address += context->state.auto_increment;
                                dma_length--;
                            } while (dma_length > 0);
                            break;

                        default:
                            printf ("[%s] Invalid DMA Operation: M68k Memory -> ???\n", __func__);
                            break;
                    }

                    break;
                case 0x2: /* VRAM Fill */
                    context->state.fill_pending = true;
                    break;

                case 0x3: /* VRAM Copy */
                    printf ("[%s] DMA Operation: VRAM Copy. (Not implemented)\n", __func__);
                    printf ("[%s] DMA Source Address = %06x.\n", __func__, context->state.dma_source);
                    printf ("[%s] DMA Dest Address = %04x.\n", __func__, context->state.address);
                    printf ("[%s] DMA Length = %04x words.\n", __func__, context->state.dma_length);
                    printf ("[%s] Increment = %d.\n", __func__, context->state.auto_increment);
                    break;
            }

        }
    }

    /* Register Writes */
    else if ((data & 0xe000) == 0x8000)
    {
        /* TODO: Writes may clear the code bits too */

        uint8_t addr = (data >> 8) & 0x1f;
        if (addr < 0x18)
        {
            context->state.regs [addr] = data;
            // printf ("[%s] reg[%02x] = %02x.\n", __func__, addr, data & 0xff);
        }
    }

    /* First half of address */
    else
    {
        /* TODO: Consider using bitfields to update these */
        context->state.address &= 0xc000;
        context->state.address |= data & 0x3fff;

        context->state.code &= 0x3c;
        context->state.code |= data >> 14;

        context->state.second_half_pending = true;
    }

    return;
}


/*
 * Read from the VDP data port.
 */
uint16_t smd_vdp_data_read (SMD_VDP_Context *context)
{
    uint16_t data = 0xffff;
    context->state.second_half_pending = false;

    /* VRAM Read */
    if (context->state.code == 0x00)
    {
        data = util_hton16 (*(uint16_t *) &context->state.vram [context->state.address]);
        context->state.address += context->state.auto_increment;
    }

    /* VSRAM Read */
    else if (context->state.code == 0x04)
    {
        printf ("[%s] VDP data port VSRAM Read not implemented.\n", __func__);
    }

    /* CRAM Read */
    else if (context->state.code == 0x08)
    {
        printf ("[%s] VDP data port CRAM Read not implemented.\n", __func__);
    }

    else
    {
        printf ("[%s] VDP data port read for code %02x not implemented.\n", __func__, context->state.code);
    }

    return data;
}


/*
 * Write to the VDP data port.
 */
void smd_vdp_data_write (SMD_VDP_Context *context, uint16_t data)
{
    context->state.second_half_pending = false;

    /* TODO: Initial fill implementation. 'instant', no timing considered. */
    /* TODO: Currently, only using the most-significant data byte.. Real
     *       hardware may write the least-significant to the very first
     *       address. */
    if (context->state.mode_2_dma_en && context->state.fill_pending)
    {
        uint8_t fill_value = data >> 8;
        for (uint16_t length = context->state.dma_length; length > 0; length--)
        {
            context->state.vram [context->state.address] = fill_value;
            context->state.address += context->state.auto_increment;
        }
        context->state.fill_pending = false;
    }

    /* VRAM Write */
    else if (context->state.code == 0x01)
    {
        *(uint16_t *) &context->state.vram [context->state.address] = util_hton16 (data);
        context->state.address += context->state.auto_increment;
    }

    /* CRAM Write */
    else if (context->state.code == 0x03)
    {
        uint32_t index = (context->state.address >> 1) & 0x3f;

        context->state.cram [index] = (uint_pixel_t) { .r = ((data >> 1) & 0x07) * 0xff / 7,
                                                       .g = ((data >> 5) & 0x07) * 0xff / 7,
                                                       .b = ((data >> 9) & 0x07) * 0xff / 7};
        context->state.address += context->state.auto_increment;
    }

    /* VSRAM Write */
    else if (context->state.code == 0x05)
    {
        uint32_t index = (context->state.address >> 1) & 0x3f;
        context->state.address += context->state.auto_increment;
        if (index < 40)
        {
            context->state.vsram [index] = data & 0x03ff;
        }
    }

    else
    {
        printf ("[%s] VDP data port write for code %02x not implemented.\n", __func__, context->state.code);
    }
}


/*
 * Check if the VDP is currently requesting an interrupt.
 */
uint8_t smd_vdp_get_interrupt (SMD_VDP_Context *context)
{
    uint8_t interrupt = context->state.interrupt;

    context->state.interrupt = 0;

    return interrupt;
}


/*
 * Check if the VDP is currently requesting an interrupt (z80).
 */
bool smd_vdp_get_z80_interrupt (SMD_VDP_Context *context)
{
    bool interrupt = context->state.z80_interrupt;

    context->state.z80_interrupt = 0;

    return interrupt;
}


/*
 * Render one line of an 8×8 pattern.
 * Supports vertical and horizontal mirroring.
 * Note: This assumes that the pattern requested is on the line.
 */
static void smd_vdp_draw_pattern_line (SMD_VDP_Context *context, uint16_t line, SMD_VDP_Pattern *pattern,
                                       uint32_t palette, int_point_t position, bool flip_h, bool flip_v,
                                       uint8_t *output, pixel_status *status, bool priority)
{
    /* Get the line within the pattern. Endian is chosen such that the
     * pixel within the line can be selected with a single bit-shift. */
    uint32_t pattern_line_index = (flip_v) ? position.y - line + 7 : line - position.y;

    /* Double resolution interlaced mode */
    if ((context->state.mode_4_interlace & 0x03) == 3)
    {
        pattern_line_index = (flip_v) ? position.y - line + 15 : line - position.y;
    }

    uint32_t pattern_line = util_ntoh32 (pattern->line [pattern_line_index]);

    int32_t destination_start = position.x;

    for (int32_t x = 0; x < 8; x++)
    {
        /* Nothing to do outside of the active area. Continue if we're to the left,
         * as the next pixel might be on-screen. Return if we're to the right. */
        if (x + position.x < 0)
        {
            continue;
        }
        else if (x + position.x >= context->screen_width)
        {
            return;
        }

        uint32_t pattern_pixel = (flip_h) ? x : 7 - x;
        uint32_t colour_index = pattern_line >> (pattern_pixel * 4) & 0x0f;

        if (colour_index != 0)
        {
            output [destination_start + x] = (palette << 4) + colour_index;
            status [destination_start + x] = (priority) ? PIXEL_HIGH_PRIORITY : PIXEL_LOW_PRIORITY;
        }
    }
}


/*
 * Render one line of the sprite layer.
 */
static void smd_vdp_draw_sprites (SMD_VDP_Context *context, uint16_t line, uint8_t *output, pixel_status *status)
{
    /* TODO: In Width=320 mode, the base-address register only provides 6 bits
     *       of the address. In H32 mode, it provides 7 bits. */
    uint16_t *sprite_table = (uint16_t *) &context->state.vram [(context->state.sprite_table_base << 9) & 0xfc00];

    uint32_t line_sprite_buffer [20];
    uint32_t line_sprite_count = 0;
    uint32_t sprite_index = 0;

    size_t pattern_size = sizeof (SMD_VDP_Pattern);
    size_t pattern_height = 8;
    int_point_t sprite_zero_position = { .x = 128, .y = 128 };

    /* Double resolution interlaced mode */
    if ((context->state.mode_4_interlace & 0x03) == 3)
    {
        pattern_size = sizeof (SMD_VDP_Pattern) * 2;
        pattern_height = 16;
        sprite_zero_position.y = 256;
    }

    /* Traverse the sprite list, filling the line sprite buffer */
    /* TODO: Only do this once - It doesn't need to happen for both low & high priority passes */
    uint32_t pixel_count = 0;
    for (int count = 0; count < context->sprites_max; count++)
    {
        SMD_VDP_Sprite_Table_Entry sprite;
        sprite.data [0] = util_ntoh16 (sprite_table [sprite_index * 4]);
        sprite.data [1] = util_ntoh16 (sprite_table [sprite_index * 4 + 1]);
        sprite.data [3] = util_ntoh16 (sprite_table [sprite_index * 4 + 3]);

        int_point_t position = { .y = sprite.y - sprite_zero_position.y };

        /* Check if the sprite is on the current line */
        /* TODO: Work out why pattern_height only works if signed */
        if (line >= position.y && line < position.y + (int) pattern_height + sprite.height * (int) pattern_height)
        {
            /* If the sprite has X=0, it masks the remaining sprites */
            if (sprite.x == 0)
            {
                break;
            }

            /* Otherwise, add the sprite to the buffer */
            line_sprite_buffer [line_sprite_count++] = sprite_index;
            pixel_count += 8 * (sprite.width + 1);
        }

        if (sprite.link == 0 || line_sprite_count == context->sprites_per_line || pixel_count >= context->screen_width)
        {
            break;
        }

        sprite_index = sprite.link;
    }

    /* Render the sprites in the line sprite buffer.
     * Done in reverse order so that the first sprite is the one left on the screen */
    while (line_sprite_count--)
    {
        SMD_VDP_Sprite_Table_Entry sprite;
        sprite.data [0] = util_ntoh16 (sprite_table [line_sprite_buffer [line_sprite_count] * 4]);
        sprite.data [1] = util_ntoh16 (sprite_table [line_sprite_buffer [line_sprite_count] * 4 + 1]);
        sprite.data [2] = util_ntoh16 (sprite_table [line_sprite_buffer [line_sprite_count] * 4 + 2]);
        sprite.data [3] = util_ntoh16 (sprite_table [line_sprite_buffer [line_sprite_count] * 4 + 3]);

        int_point_t position = { .x = sprite.x - sprite_zero_position.x,
                                 .y = sprite.y - sprite_zero_position.y };

        uint32_t tile_y = (line - position.y) / pattern_height;
        int_point_t tile_position = { .y = position.y + tile_y * pattern_height };

        /* Update tile_y to account for v-flip, for use by the pattern-index calculation below */
        tile_y = (sprite.v_flip) ? sprite.height - tile_y : tile_y;

        for (uint32_t tile_x = 0; tile_x < sprite.width + 1; tile_x++)
        {
            /* For the pattern index account for h-flip. */
            uint32_t pattern_index = sprite.pattern + tile_y + (sprite.h_flip ? sprite.width - tile_x : tile_x) * (sprite.height + 1);

            SMD_VDP_Pattern *pattern = (SMD_VDP_Pattern *) &context->state.vram [pattern_index * pattern_size];
            tile_position.x = position.x + tile_x * 8;

            smd_vdp_draw_pattern_line (context, line, pattern, sprite.palette, tile_position, sprite.h_flip, sprite.v_flip,
                                       output, status, sprite.priority);
        }
    }
}


/*
 * Render one line of the background layer.
 */
static void smd_vdp_draw_background (SMD_VDP_Context *context, uint16_t line, uint16_t *name_table,
                                     uint16_t h_scroll, const uint16_t v_scroll [20],
                                     uint8_t *output, pixel_status *status)
{
    uint16_t num_rows;
    uint16_t num_cols;

    size_t pattern_size = sizeof (SMD_VDP_Pattern);
    uint32_t tile_height = 8;

    /* Double resolution interlaced mode */
    if ((context->state.mode_4_interlace & 0x03) == 3)
    {
        pattern_size = sizeof (SMD_VDP_Pattern) * 2;
        tile_height = 16;
    }

    /* Plane size - Width */
    switch (context->state.plane_size & 0x03)
    {
        case 0x00:
            num_cols = 32;
            break;
        case 0x01:
            num_cols = 64;
            break;
        case 0x02:
            /* Invalid */
            return;
        case 0x03:
        default:
            num_cols = 128;
            break;
    }

    /* Plane size - Height */
    switch (context->state.plane_size & 0x30)
    {
        case 0x00:
            num_rows = 32;
            break;
        case 0x10:
            num_rows = 64;
            break;
        case 0x20:
            /* Invalid */
            return;
        case 0x30:
        default:
            num_rows = 128;
            break;
    }

    /* Name table cannot exceed 8 KiB */
    if (num_rows * num_cols > 4096)
    {
        /* Invalid */
        return;
    }

    uint16_t h_scroll_fine = h_scroll & 0x07;
    uint16_t h_scroll_coarse = h_scroll >> 3;

    /* Render in 16-pixel-wide slices to support vertical scrolling */
    for (size_t slice = 0; slice < context->screen_width_tiles / 2; slice++)
    {
        uint16_t v_scroll_fine = v_scroll [slice] & (tile_height - 1);

        /* Name-table row for this slice */
        uint16_t tile_y = ((line + v_scroll [slice]) / tile_height) % num_rows;
        uint16_t *name_table_row = &name_table [tile_y * num_cols];

        int_point_t position; /* Position of the pattern on the display */
        position.y = tile_height * ((line + v_scroll_fine) / tile_height) - v_scroll_fine;

        /* TODO: For now this may result in more writing than necessary, as the last
         *       tile drawn by this loop could spill past the 16-pixel slice, which
         *       will then be immediately overwritten when that next slice is written. */

        /* TODO: The opposite is true too... The next slice could spill back and overwrite
         *       parts of this slice as the only bounds checking in smd_vdp_draw_pattern_line
         *       is the active-area bounds checking. */

        int32_t screen_tile_x = slice * 2 - 1;
        position.x = 8 * screen_tile_x + h_scroll_fine;
        SMD_VDP_Name_Table_Entry tile;
        SMD_VDP_Pattern *pattern;

        /* Note for name_table_row calculation: Starting at -1, subtracting a maximum coarse-scroll
         * of 127 gives a minimum value of -128. Add +128 to keep the result positive. */

        /* Depending on the horizontal scroll, this slice may be made up of either two or three tiles */
        if (h_scroll_fine != 0)
        {
            /* Left tile (partial) */
            tile.data = util_ntoh16 (name_table_row [(screen_tile_x - h_scroll_coarse + 128) % num_cols]);
            pattern = (SMD_VDP_Pattern *) &context->state.vram [(tile.pattern) * pattern_size];
            smd_vdp_draw_pattern_line (context, line, pattern, tile.palette, position, tile.h_flip, tile.v_flip,
                                       output, status, tile.priority);
        }

        /* Left tile */
        screen_tile_x += 1;
        position.x += 8;
        tile.data = util_ntoh16 (name_table_row [(screen_tile_x - h_scroll_coarse + 128) % num_cols]);
        pattern = (SMD_VDP_Pattern *) &context->state.vram [(tile.pattern) * pattern_size];
        smd_vdp_draw_pattern_line (context, line, pattern, tile.palette, position, tile.h_flip, tile.v_flip,
                                   output, status, tile.priority);

        /* Right tile */
        screen_tile_x += 1;
        position.x += 8;
        tile.data = util_ntoh16 (name_table_row [(screen_tile_x - h_scroll_coarse + 128) % num_cols]);
        pattern = (SMD_VDP_Pattern *) &context->state.vram [(tile.pattern) * pattern_size];
        smd_vdp_draw_pattern_line (context, line, pattern, tile.palette, position, tile.h_flip, tile.v_flip,
                                   output, status, tile.priority);
    }
}


/*
 * Render one active line of output for the Mega Drive VDP.
 * Note: For now, this assumes Mode-5, 320x224.
 */
void smd_vdp_render_line (SMD_VDP_Context *context, uint16_t line)
{
    /* Index into active area */
    uint32_t line_start = line * context->frame_buffer.width;

    /* Backdrop */
    uint8_t backdrop = context->state.backdrop_colour & 0x3f;
    context->frame_buffer.backdrop [line] = context->state.cram [backdrop];

    /* If blanking is enabled, stop now, leaving the active area with only the backdrop colour. */
    if (!context->state.mode_2_blank)
    {
        uint_pixel_t pixel_colour = context->state.cram [backdrop];

        for (int x = 0; x < context->frame_buffer.width; x++)
        {
            context->frame_buffer.active_area [line_start + x] = pixel_colour;
        }

        /* TODO: Any work that occurs even when blanking is enabled.
         *       Eg, like sprite-overflow on the SMS */
        return;
    }

    uint32_t field_line = line;

    /* Double resolution interlace mode */
    if ((context->state.mode_4_interlace & 0x03) == 3)
    {
        field_line = line / 2;
    }

    uint16_t v_scroll_a [20];
    uint16_t v_scroll_b [20];

    if (context->state.mode_3 & 0x04)
    {
        /* TODO: Consider updating this upon vsram/register write instead of per-line. */
        for (size_t i = 0; i < 20; i++)
        {
            v_scroll_a [i] = context->state.vsram [0 + 2 * i];
            v_scroll_b [i] = context->state.vsram [1 + 2 * i];
        }
    }
    else
    {
        for (size_t i = 0; i < 20; i++)
        {
            v_scroll_a [i] = context->state.vsram [0];
            v_scroll_b [i] = context->state.vsram [1];
        }
    }

    uint16_t *h_scroll_table = (uint16_t *) &context->state.vram [(context->state.h_scroll_data_base & 0x3f) << 10];
    uint16_t h_scroll_a = 0;
    uint16_t h_scroll_b = 0;

    switch (context->state.mode_3 & 0x03)
    {
        case 0: /* Full screen scrolling */
            h_scroll_a = util_ntoh16 (h_scroll_table [0]) & 0x03ff;
            h_scroll_b = util_ntoh16 (h_scroll_table [1]) & 0x03ff;
            break;

        case 1: /* Invalid */
            printf ("[%s] Invalid scroll mode not implemented.\n", __func__);
            break;

        case 2: /* Scrolling per strip of 8 lines */
            h_scroll_a = util_ntoh16 (h_scroll_table [(field_line & 0xf8) * 2 + 0]) & 0x03ff;
            h_scroll_b = util_ntoh16 (h_scroll_table [(field_line & 0xf8) * 2 + 1]) & 0x03ff;
            break;

        case 3: /* Scrolling per line */
            h_scroll_a = util_ntoh16 (h_scroll_table [field_line * 2 + 0]) & 0x03ff;
            h_scroll_b = util_ntoh16 (h_scroll_table [field_line * 2 + 1]) & 0x03ff;
            break;
    }

    /* Check if this line contains the Window Plane instead of Plane A.
     * TODO: - Confirm the border line is correct when positioned at the top.
     *       - Support for horizontal window position */
    bool line_is_window = false;
    uint32_t window_v_position = context->state.window_v_pos * 8;
    if ((context->state.window_v_down == 0 && line <  window_v_position) ||
        (context->state.window_v_down == 1 && line >= window_v_position))
    {
        line_is_window = true;
    }

    uint16_t *name_table_b = (uint16_t *) &context->state.vram [(context->state.plane_b_name_table_base & 0x07) << 13];
    uint16_t *name_table_a = (uint16_t *) &context->state.vram [(context->state.plane_a_name_table_base & 0x38) << 10];
    uint16_t *name_table_w = (uint16_t *) &context->state.vram [(context->state.window_name_table_base  & 0x3e) << 10];

    /* Plane A */
    uint8_t plane_a_output [320];
    pixel_status plane_a_status [320] = { PIXEL_NONE };
    if (line_is_window)
    {
        smd_vdp_draw_background (context, line, name_table_w, 0, v_scroll_none, plane_a_output, plane_a_status);
    }
    else
    {
        smd_vdp_draw_background (context, line, name_table_a, h_scroll_a, v_scroll_a, plane_a_output, plane_a_status);
    }

    /* Plane B */
    uint8_t plane_b_output [320];
    pixel_status plane_b_status [320] = { PIXEL_NONE };
    smd_vdp_draw_background (context, line, name_table_b, h_scroll_b, v_scroll_b, plane_b_output, plane_b_status);

    /* Sprites */
    uint8_t sprite_output [320];
    pixel_status sprite_status [320] = { PIXEL_NONE };
    smd_vdp_draw_sprites (context, line, sprite_output, sprite_status);

    /* Combine layers into output */
    if (context->state.mode_4_shadow_and_hilight)
    {
        /* TODO:
         *  - High-priority background tiles also affect other tiles (sprites and background)
         *    Sprites, backdrop, and other background are all drawn with normal brightness if
         *    one of the background outputs is high priority (even if transparent)
         *  - Sprite pixels with value 0x3e cause the background/backdrop to be drawn bright
         *  - Backdrop in active area defaults to half brightness
         *  - If a background tile has high priority, the 8x8 block of backdrop will be
         *    drawn with normal brightness.
         *  - Charles MacDonald document says that 0x0e/0x1e/0x2e are always normal brightness.
         *
         * Done:
         *  - Low priority tiles, sprites or background, are drawn in shadow
         *  - Sprite pixels with value 0x3f cause the background/backdrop to be drawn with in shadow.
         */

        for (uint32_t x = 0; x < context->screen_width; x++)
        {
            uint8_t colour_index = backdrop;
            bool shadow = false;

            if (sprite_status [x] != PIXEL_NONE && sprite_output [x] == 0x3f)
            {
                shadow = true;
            }

            if (sprite_status [x] == PIXEL_HIGH_PRIORITY && sprite_output [x] != 0x3f)
            {
                colour_index = sprite_output [x];
            }
            else if (plane_a_status [x] == PIXEL_HIGH_PRIORITY)
            {
                colour_index = plane_a_output [x];
            }
            else if (plane_b_status [x] == PIXEL_HIGH_PRIORITY)
            {
                colour_index = plane_b_output [x];
            }
            else if (sprite_status [x] == PIXEL_LOW_PRIORITY && sprite_output [x] != 0x3f)
            {
                colour_index = sprite_output [x];
                shadow = true;
            }
            else if (plane_a_status [x] == PIXEL_LOW_PRIORITY)
            {
                colour_index = plane_a_output [x];
                shadow = true;
            }
            else if (plane_b_status [x] == PIXEL_LOW_PRIORITY)
            {
                colour_index = plane_b_output [x];
                shadow = true;
            }

            uint_pixel_t pixel_colour = context->state.cram [colour_index];

            if (shadow)
            {
                context->frame_buffer.active_area [line_start + x] = (uint_pixel_t) { .r = pixel_colour.r / 2,
                                                                                      .g = pixel_colour.g / 2,
                                                                                      .b = pixel_colour.b / 2 };
            }
            else
            {
                context->frame_buffer.active_area [line_start + x] = pixel_colour;
            }
        }
    }
    else
    {
        for (uint32_t x = 0; x < context->screen_width; x++)
        {
            uint8_t colour_index = backdrop;

            if (sprite_status [x] == PIXEL_HIGH_PRIORITY)
            {
                colour_index = sprite_output [x];
            }
            else if (plane_a_status [x] == PIXEL_HIGH_PRIORITY)
            {
                colour_index = plane_a_output [x];
            }
            else if (plane_b_status [x] == PIXEL_HIGH_PRIORITY)
            {
                colour_index = plane_b_output [x];
            }
            else if (sprite_status [x] == PIXEL_LOW_PRIORITY)
            {
                colour_index = sprite_output [x];
            }
            else if (plane_a_status [x] == PIXEL_LOW_PRIORITY)
            {
                colour_index = plane_a_output [x];
            }
            else if (plane_b_status [x] == PIXEL_LOW_PRIORITY)
            {
                colour_index = plane_b_output [x];
            }

            context->frame_buffer.active_area [line_start + x] = context->state.cram [colour_index];
        }
    }
}


/*
 * Called once per frame to update parameters based on the mode.
 */
void smd_vdp_update_mode (SMD_VDP_Context *context)
{
    context->lines_total = (context->format == VIDEO_FORMAT_PAL) ? 313 : 262;

    if ((context->state.mode_4 & 0x81) == 0x00)
    {
        /* H32 Mode */
        context->screen_width = 256;
        context->screen_width_tiles = 32;
        context->sprites_per_line = 16;
        context->sprites_max = 64;
    }
    else
    {
        /* H40 Mode */
        context->screen_width = 320;
        context->screen_width_tiles = 40;
        context->sprites_per_line = 20;
        context->sprites_max = 80;
    }

    context->frame_buffer.width = context->screen_width;

    /* TODO: 240 line "V30" mode */
    context->lines_active = 224;

    /* Rather than actually generating an interlaced signal, double the frame buffer height
     * during double-resolution interlace mode. Each emulated active line can output both
     * the even and odd lines to the frame buffer. */
    if ((context->state.mode_4_interlace & 0x03) == 3)
    {
        /* TODO: Multiply the pixel-aspect-ratio by 2 to keep the same screen-aspect-ratio */
        /* TODO: Consider, should the target be a screen aspect ratio instead of a pixel aspect ratio? */
        context->frame_buffer.height = context->lines_active * 2;
    }
    else
    {
        context->frame_buffer.height = context->lines_active;
    }

}


/*
 * Run one scanline on the VDP.
 */
void smd_vdp_run_one_scanline (SMD_VDP_Context *context)
{
    /* Update the V-Counter */
    context->state.line = (context->state.line + 1) % context->lines_total;

    /* If this is the first line, update the mode */
    if (context->state.line == 0)
    {
        smd_vdp_update_mode (context);

        if (context->state.mode_4_interlace & 0x01)
        {
            context->state.odd_field ^= 1;
        }
        else
        {
            context->state.odd_field = false;
        }
    }

    /* If this is an active line, render it */
    if (context->state.line < context->lines_active)
    {
        bool interlace_mode = ((context->state.mode_4_interlace & 0x03) == 3);

        if (interlace_mode)
        {
            /* Render both the even and odd lines */
            smd_vdp_render_line (context, context->state.line * 2);
            smd_vdp_render_line (context, context->state.line * 2 + 1);
        }
        else
        {
            smd_vdp_render_line (context, context->state.line);
        }
    }

    /* If this the final active line, copy the frame for output to the user */
    if (context->state.line == context->lines_active - 1)
    {
        snepulator_frame_done (&context->frame_buffer);
    }

    /* Line Interrupt */
    if (context->state.line == 0 || context->state.line > 224)
    {
        context->state.line_interrupt_counter = context->state.regs [10];
    }
    else
    {
        context->state.line_interrupt_counter -= 1;
    }

    if (context->state.line_interrupt_counter == 0xff && context->state.mode_1_horizontal_int_en)
    {
        context->state.interrupt = 4;
        context->state.line_interrupt_counter = context->state.regs [10];
    }

    /* TODO: Confirm, but it may be that a line-interrupt happening at the
     *       same time as a vblank interrupt can mask the vblank interrupt */

    /* VBlank Interrupt (m68k) */
    if (context->state.line == 224 && context->state.mode_2_vertical_int_en)
    {
        /* VBlank has interrupt priority 6 (highest from the VDP) */
        context->state.interrupt = 6;
    }

    /* VBlank Interrupt (z80). Not affected by the interrupt enable bit. */
    if (context->state.line == 224)
    {
        context->state.z80_interrupt = true;
    }


    return;
}


/*
 * Create an SMD VDP context with power-on defaults.
 */
SMD_VDP_Context *smd_vdp_init (void *parent,
                               uint16_t (* memory_read_16)  (void *, uint32_t),
                               void (* frame_done) (void *))
{
    SMD_VDP_Context *context;

    static bool first = true;
    if (first)
    {
        /* Once-off initialisations */
        first = false;
        smd_vdp_init_hv_counter ();
    }

    context = calloc (1, sizeof (SMD_VDP_Context));
    if (context == NULL)
    {
        snepulator_error ("Error", "Unable to allocate memory for SMD_VDP_Context");
        return NULL;
    }

    context->parent = parent;
    context->memory_read_16  = memory_read_16;
    context->frame_done = frame_done;

    smd_vdp_update_mode (context);

    return context;
}
