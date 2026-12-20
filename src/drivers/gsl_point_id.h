/**
 * gsl_point_id.h
 * Silead GSLx680 point-ID / filtering algorithm, vendor supplied (gsl_point_id.c carries its own
 * license). Single instance: all state is static in gsl_point_id.c.
 **/
#ifndef _GSL_POINT_ID_H
#define _GSL_POINT_ID_H

#ifdef __cplusplus
extern "C" {
#endif

struct gsl_touch_info
{
    int x[10];
    int y[10];
    int id[10];
    int finger_num;
};

unsigned int gsl_mask_tiaoping(void);
unsigned int gsl_version_id(void);
void gsl_alg_id_main(struct gsl_touch_info *cinfo);
void gsl_DataInit(unsigned int *conf_in);

#ifdef __cplusplus
}
#endif

#endif
