#include <stdlib.h>
#include <string.h>
#include "math.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ui_common.h"
#include "page.h"
#include "math.h"
#include "display/graphics.h"
#include "display/display_control.h"
#include "profile/settings.h"
#include "esp_log.h"
#include "esp_timer.h"

#define MAX_PAGE_STORAGE_COUNT 10
#define TOAST_TRANSITION_DURATION 200000

typedef enum
{
    QUEUE_EVENT_UPDATE,
    QUEUE_EVENT_TOAST,
    QUEUE_EVENT_REFRESH
} ui_shell_queue_event_t;

typedef struct
{
    ui_shell_queue_event_t event_type;
    int num;
    char *msg;
} ui_shell_queue_info_t;

typedef struct
{
    char *message;
    int64_t start_time;
    display_orientation_t orientation;
    int duration;
    int last_offset[2];
    bool animating;
} ui_toast_t;

typedef struct ui_shell_t
{
    ui_toast_t toast;
    ui_page_t *current_page;
    ui_page_t *page_backlog;
    // popup backlog=null -> close popup
    ui_page_t *current_popup;
    ui_page_t *popup_backlog;
    ui_page_t **page_storage;
    int key_backlog;
    display_format_t formats[2];
    display_orientation_t orientation;
    int interval;
    QueueHandle_t queue;
    bool wakeup;
    bool connectivity[2];
} ui_shell_t;

ui_shell_t *current_shell = NULL;

static void toast_get_region(ui_toast_t *toast, display_rect_t *bound, display_format_t format,
                      display_orientation_t orientation)
{
    int logical_height = orientation == DISPLAY_ORIENTATION_HORIZONTAL ?
                         DISPLAY_HEIGHT_PAL : DISPLAY_WIDTH_PAL;
    display_vector_t toast_origin = display_coordinate_compensation(18,
                                    logical_height - 14, format);
    int text_length;
    display_vector_t text_size;
    int selected_width = orientation == DISPLAY_ORIENTATION_HORIZONTAL ?
                                      DISPLAY_WIDTH_PAL : DISPLAY_HEIGHT_PAL;
    text_position_descriptor_t *descriptor = font_measure_text(toast->message, format,
        selected_width - 64, &text_length, &text_size);
    int toast_height = text_size.y + 6;

    *bound = (display_rect_t) {
        .x = toast_origin.x,
        .y = toast_origin.y - toast_height,
        .width = text_size.x + 12 + 1,
        .height = toast_height + 1
    };

    free(descriptor);
}

static void ui_shell_clear_toast(ui_shell_t *shell, bool update)
{
    display_rect_t bound[2];
    toast_get_region(&shell->toast, &bound[0], shell->formats[0], shell->toast.orientation);
    toast_get_region(&shell->toast, &bound[1], shell->formats[1], shell->toast.orientation);

    display_rect_translate(&bound[0], shell->toast.last_offset[0], 0);
    display_rect_translate(&bound[1], shell->toast.last_offset[1], 0);

    display_rect_expand(&bound[0], 1, 1);
    display_rect_expand(&bound[1], 1, 1);

    display_fill_rect(2, shell->toast.orientation, &bound[0], DISPLAY_COLOR_TRANSPARENT);
    display_fill_rect(3, shell->toast.orientation, &bound[1], DISPLAY_COLOR_TRANSPARENT);

    if (update)
    {
        display_update(0, shell->toast.orientation, &bound[0]);
        display_update(1, shell->toast.orientation, &bound[1]);
    }
}

static void ui_shell_close_toast(ui_shell_t *shell)
{
    ui_shell_clear_toast(shell, true);

    // Free toast
    if (shell->toast.message)
    {
        free(shell->toast.message);
        shell->toast.message = NULL;
    }
    shell->toast.animating = false;
}

static void ui_shell_sync_toast(ui_shell_t *shell, char *msg, int duration)
{
    if (shell == NULL) return;
    int64_t current_time = esp_timer_get_time();
    if (shell->toast.message != NULL)
    {
        if (current_time - shell->toast.start_time > (int64_t)shell->toast.duration * 1000000 ||
           duration < 0 || msg != NULL)
            ui_shell_close_toast(shell);
    }
    // Draw toast
    if (msg != NULL)
    {
        shell->toast.message = msg;
        shell->toast.orientation = shell->orientation;
        shell->toast.duration = duration;
        shell->toast.start_time = current_time;
    }

    if (shell->toast.message != NULL)
    {
        display_rect_t bound_primary, bound_secondary;
        toast_get_region(&shell->toast, &bound_primary, shell->formats[0],
                         shell->orientation);
        toast_get_region(&shell->toast, &bound_secondary, shell->formats[1],
                         shell->orientation);

        int current_offset[2];
        bool animation_stop = false;
        if (current_time > shell->toast.start_time + (shell->toast.duration - 1) *
            1000000)
        {
            shell->interval = 10;
        }
        if (current_time < shell->toast.start_time + TOAST_TRANSITION_DURATION)
        {
            shell->toast.animating = true;
            current_offset[0] = (int)(-powf(1 - (float)(current_time -
                shell->toast.start_time) / TOAST_TRANSITION_DURATION, 2) *
                (bound_primary.x + bound_primary.width));
            current_offset[1] = (int)(-powf(1 - (float)(current_time -
                shell->toast.start_time) / TOAST_TRANSITION_DURATION, 2) *
                (bound_secondary.x + bound_secondary.width));
        }
        else if (current_time > shell->toast.start_time + shell->toast.duration *
                 1000000 - TOAST_TRANSITION_DURATION)
        {
            shell->toast.animating = true;
            current_offset[0] = (int)(-powf((float)(shell->toast.start_time +
                shell->toast.duration * 1000000 - TOAST_TRANSITION_DURATION -
                current_time) / TOAST_TRANSITION_DURATION, 2) * (bound_primary.x +
                bound_primary.width));
            current_offset[1] = (int)(-powf((float)(shell->toast.start_time +
                shell->toast.duration * 1000000 - TOAST_TRANSITION_DURATION -
                current_time) / TOAST_TRANSITION_DURATION, 2) * (bound_secondary.x +
                bound_secondary.width));
        }
        else
        {
            current_offset[0] = 0;
            current_offset[1] = 0;
            animation_stop = true;
        }

        display_rect_translate(&bound_primary, current_offset[0], 0);
        display_rect_translate(&bound_secondary, current_offset[1], 0);
        if (shell->toast.animating)
        {
            ui_shell_clear_toast(shell, false);
            shell->interval = 10;
            display_fill_rounded_rect(2, shell->orientation, &bound_primary,
                                      DISPLAY_COLOR_BLACK, 3);
            display_draw_rounded_rect(2, shell->orientation, &bound_primary,
                                      DISPLAY_COLOR_WHITE, 3, 1);
            if (shell->orientation != DISPLAY_ORIENTATION_VERTICAL_TILED)
            {
                display_fill_rounded_rect(3, shell->orientation, &bound_secondary, DISPLAY_COLOR_BLACK, 3);
                display_draw_rounded_rect(3, shell->orientation, &bound_secondary, DISPLAY_COLOR_WHITE, 3, 1);
            }

            int text_length;
            display_vector_t text_size;

            int selected_width = shell->orientation == DISPLAY_ORIENTATION_HORIZONTAL ?
                                 DISPLAY_WIDTH_PAL : DISPLAY_HEIGHT_PAL;
            text_position_descriptor_t *descriptor_primary = font_measure_text(shell->toast.message,
                                       shell->formats[0], selected_width - 64,
                                       &text_length, &text_size);
            text_position_descriptor_t *descriptor_secondary = font_measure_text(shell->toast.message,
                                       shell->formats[1],
                                       selected_width - 64, &text_length, &text_size);
            display_draw_text(2, shell->orientation, bound_primary.x + 6,
                bound_primary.y + 3, descriptor_primary, text_length,
                DISPLAY_COLOR_WHITE, shell->formats[0]);

            if (shell->orientation != DISPLAY_ORIENTATION_VERTICAL_TILED)
                display_draw_text(3, shell->orientation, bound_secondary.x + 6,
                    bound_secondary.y + 3, descriptor_secondary, text_length,
                    DISPLAY_COLOR_WHITE, shell->formats[1]);
            free(descriptor_primary);
            free(descriptor_secondary);
            display_rect_expand(&bound_primary, 1, 1);
            display_rect_expand(&bound_secondary, 1, 1);

            display_rect_t animated_bound_primary, animated_bound_secondary;
            toast_get_region(&shell->toast, &animated_bound_primary, shell->formats[0],
                             shell->orientation);
            toast_get_region(&shell->toast, &animated_bound_secondary, shell->formats[1],
                             shell->orientation);
            display_rect_translate(&animated_bound_primary, shell->toast.last_offset[0], 0);
            display_rect_translate(&animated_bound_secondary, shell->toast.last_offset[1], 0);
            display_rect_expand(&animated_bound_primary, 1, 1);
            display_rect_expand(&animated_bound_secondary, 1, 1);
            display_rect_union(&animated_bound_primary, &bound_primary);
            display_rect_union(&animated_bound_secondary, &bound_secondary);
            display_update(0, shell->orientation, &animated_bound_primary);
            display_update(1, shell->orientation, &animated_bound_secondary);
            memcpy(shell->toast.last_offset, current_offset, 2 * sizeof(int));
            if (animation_stop)
                shell->toast.animating = false;
        }
    }
}

void ui_shell_show_toast(ui_shell_t *shell, char *message, int duration)
{
    if (shell == NULL) return;
    char *msg_copy = NULL;
    if (message != NULL)
    {
        msg_copy = strdup(message);
    }
    int result = xQueueSendToBack(shell->queue, (&(ui_shell_queue_info_t) {
        .event_type = QUEUE_EVENT_TOAST, .num = duration, .msg = msg_copy
    }), configTICK_RATE_HZ);
    if (result != pdTRUE && msg_copy) free(msg_copy);
}

static void show_backlog(ui_shell_t *shell, ui_page_t *page, ui_page_t **backlog)
{
    for(int i = 0; i < MAX_PAGE_STORAGE_COUNT; i++)
        if (shell->page_storage[i] == page)
        {
            *backlog = page;
            xQueueSendToBack(shell->queue, &(ui_shell_queue_info_t) {
                .event_type = QUEUE_EVENT_UPDATE
            }, configTICK_RATE_HZ);
            return;
        }
}

void ui_shell_close_popup(ui_shell_t *shell)
{
    shell->popup_backlog = NULL;
    xQueueSendToBack(shell->queue, &(ui_shell_queue_info_t){
        .event_type = QUEUE_EVENT_UPDATE
    }, configTICK_RATE_HZ);
}

void ui_shell_show_page(ui_shell_t *shell, ui_page_t *page)
{
    ui_shell_close_popup(shell);
    show_backlog(shell, page, &shell->page_backlog);
}

void ui_shell_show_popup(ui_shell_t *shell, ui_page_t *page)
{
    if (page != shell->current_page && page != shell->page_backlog)
        show_backlog(shell, page, &shell->popup_backlog);
}

void ui_shell_refresh(ui_shell_t *shell)
{
    xQueueSendToBack(shell->queue, &(ui_shell_queue_info_t) {
        .event_type = QUEUE_EVENT_REFRESH
    }, configTICK_RATE_HZ);
}

void ui_shell_add_page(ui_shell_t *shell, ui_page_t *page)
{
    for (int i = 0; i < MAX_PAGE_STORAGE_COUNT; i++)
        if (shell->page_storage[i] == page) return;
    for (int i = 0; i < MAX_PAGE_STORAGE_COUNT; i++)
    {
        if (shell->page_storage[i] == NULL)
        {
            shell->page_storage[i] = page;
            page->parent = shell;
            break;
        }
    }
}

ui_page_t *ui_shell_find_page(ui_shell_t *shell, ui_page_type_t type)
{
    if (shell == NULL) return NULL;
    for(int i = 0; i < MAX_PAGE_STORAGE_COUNT; i++)
        if (shell->page_storage[i] != NULL && shell->page_storage[i]->type == type)
            return shell->page_storage[i];
    return NULL;
}

ui_page_t *ui_shell_get_current_page(ui_shell_t *shell)
{
    if (!shell) return NULL;
    return shell->current_page;
}

display_orientation_t ui_shell_get_orientation(ui_shell_t *shell)
{
    return shell->orientation;
}

void ui_shell_send_key(ui_shell_t *shell, int key_code)
{
    shell->key_backlog = key_code;
    xQueueSendToBack(shell->queue, &(ui_shell_queue_info_t){
        .event_type = QUEUE_EVENT_UPDATE
    }, configTICK_RATE_HZ);
}

ui_shell_t *ui_shell_create()
{
    ui_shell_t *result = (ui_shell_t*)calloc(1, sizeof(ui_shell_t));
    result->formats[0] = DISPLAY_FORMAT_PAL;
    result->formats[1] = DISPLAY_FORMAT_PAL;
    result->orientation = DISPLAY_ORIENTATION_HORIZONTAL;
    result->page_storage = (ui_page_t**)calloc(sizeof(ui_shell_t*) * MAX_PAGE_STORAGE_COUNT, 1);
    result->key_backlog = -1;
    result->toast.message = NULL;
    result->queue = xQueueCreate(10, sizeof(ui_shell_queue_info_t));
    current_shell = result;
    return (ui_shell_t*)result;
}

void ui_shell_acquire_interval(ui_shell_t *shell, int interval)
{
    if (interval < shell->interval)
        shell->interval = interval;
}

void ui_shell_set_wakeup(ui_shell_t *shell)
{
    if (shell)
        shell->wakeup = true;
}

void ui_shell_mainloop(ui_shell_t *shell)
{
    if (shell != NULL)
        for (;;)
        {
            ui_shell_queue_info_t queue_info = { .event_type = QUEUE_EVENT_UPDATE };
            xQueueReceive(shell->queue, &queue_info, shell->interval / portTICK_PERIOD_MS);
            shell->interval = 500;
            // Show page in backlog
            if (shell->page_backlog != NULL)
            {
                if (shell->page_backlog != shell->current_page)
                {
                    shell->current_page = shell->page_backlog;
                    ui_page_on_show(shell->current_page);
                }
            }
            bool popup_changed = shell->popup_backlog != shell->current_popup;
            bool popup_show = shell->popup_backlog != NULL && shell->current_popup == NULL;
            shell->current_popup = shell->popup_backlog;

            if (popup_changed)
            {
                if (shell->current_popup != NULL)
                    ui_page_on_show(shell->current_popup);
            }

            ui_page_t *current = shell->current_page;
            ui_page_t *current_popup = shell->current_popup;
            ui_page_t *current_active = current_popup == NULL ? current : current_popup;

            if (current != NULL && shell->wakeup)
            {
                ui_page_on_wakeup(current);
                shell->wakeup = false;
            }
            if (current_active != NULL && shell->key_backlog != -1)
            {
                ui_page_on_key_event(current_active,shell->key_backlog);
                shell->key_backlog = -1;
            }
            for (int i = 0; i < MAX_PAGE_STORAGE_COUNT; i++)
            {
                if (shell->page_storage[i] == NULL) continue;
                ui_page_on_mainloop(shell->page_storage[i],
                    shell->page_storage[i] == current ||
                    shell->page_storage[i] == current_active);
            }
            if (current != NULL)
            {
                display_format_t formats[2];
                display_control_get_formats(formats);
                bool connectivity[2];
                display_get_connectivity(connectivity);
                display_orientation_t new_orientation = (display_orientation_t)
                                    wkc_settings_get_current()->display.orientation;
                bool format_changed = memcmp(shell->formats, formats,
                                             sizeof(shell->formats));
                bool orientation_changed = shell->orientation != new_orientation;
                bool connectivity_changed = memcmp(shell->connectivity, connectivity,
                                                   sizeof(shell->connectivity));
                bool force_refresh = false;
                if (format_changed ||
                    orientation_changed ||
                    queue_info.event_type == QUEUE_EVENT_REFRESH ||
                    connectivity_changed || popup_changed)
                {
                    if (format_changed || orientation_changed)
                    {
                        ui_shell_show_toast(shell, NULL, -1);
                        display_clear_screen(0, true);
                        display_clear_screen(1, true);
                    }
                    if (format_changed || connectivity_changed)
                    {
                        display_invalidate_alignment();
                        display_wait_for_alignment();
                    }
                    if (!popup_show)
                    {
                        ui_page_on_refresh(current);
                        force_refresh = true;
                    }
                    if (current_popup != NULL && !popup_show)
                        ui_page_on_refresh(current_popup);
                    memcpy(shell->formats, formats, sizeof(shell->formats));
                    memcpy(shell->connectivity, connectivity, sizeof(shell->connectivity));
                    shell->orientation = new_orientation;
                }

                display_format_t draw_formats[2];
                memcpy(draw_formats, shell->formats, sizeof(draw_formats));
                // Pause draw events when popup shows
                if (force_refresh || current_popup == NULL)
                    ui_page_on_draw(current, draw_formats, shell->orientation);
                if (current_popup != NULL)
                    ui_page_on_draw(current_popup, draw_formats, shell->orientation);

            }
            if (queue_info.event_type == QUEUE_EVENT_TOAST)
                ui_shell_sync_toast(shell, queue_info.msg, queue_info.num);
            else
                ui_shell_sync_toast(shell, NULL, 0);
        }
}

ui_shell_t *ui_shell_get_current()
{
    return current_shell;
}

ui_page_t *ui_shell_get_popup(ui_shell_t *shell)
{
    return shell == NULL ? NULL : shell->current_popup;
}