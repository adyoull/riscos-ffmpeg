#ifndef FAKE_RISCOS_H
#define FAKE_RISCOS_H
#define FAKE_SW 1280
#define FAKE_SH 720
extern int fake_desktop, fake_taskwindow, fake_visual, fake_close_after, fake_escape_after;
extern int fake_swaps, fake_locked, fake_tasks_open, fake_windows_open, fake_force_redraws;
extern int fake_swap_interval, fake_render_buffer, fake_win_w, fake_win_h;
extern unsigned char *fake_shown;
extern int fake_surf_w, fake_surf_h, fake_surf_pitch;
extern int fake_scr_w, fake_scr_h, fake_wa[4], fake_plots, fake_surfaces;
extern int fake_swap_would_wait, fake_would_wait_asks;
extern int fake_window_scale, fake_surf_scale;
extern int fake_gpu, fake_present, fake_gpu_win, fake_gpu_w, fake_gpu_h, fake_gpu_swaps, fake_gpu_scale;
extern int fake_egl_redraws, fake_gpu_surfaces, fake_ctx_current, fake_contexts;
extern int fake_gpu_plots, fake_present_wa, fake_gpu_wa, fake_gpu_wa_w, fake_gpu_wa_h, fake_gpu_late;
extern int fake_render_size_ok, fake_render_w, fake_render_h, fake_lock_present;
extern void (*fake_gpu_size)(int win, int *w, int *h);
extern int fake_video_draws, fake_video_bad, fake_video_w, fake_video_h, fake_video_fail, fake_videos;
#endif
