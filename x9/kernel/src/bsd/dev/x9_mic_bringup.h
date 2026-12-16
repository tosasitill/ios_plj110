#ifndef X9_MIC_BRINGUP_H
#define X9_MIC_BRINGUP_H
#ifdef __cplusplus
extern "C" {
#endif
/* One bounded boot capture through the real PLJ110 board/VUL1 path. */
int x9_mic_bringup_bind(void);
int x9_mic_bringup_run(unsigned ms);
#ifdef __cplusplus
}
#endif
#endif
