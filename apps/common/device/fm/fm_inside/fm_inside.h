#ifndef _FM_INSIDE_H_
#define _FM_INSIDE_H_

#if(TCFG_FM_INSIDE_ENABLE == ENABLE)

#if DAC2IIS_EN
#define FM_DAC_OUT_SAMPLERATE  44100L
#else
#define FM_DAC_OUT_SAMPLERATE  44100L
#endif

/************************************************************
*真台少：                               假台多：

*增大  FMSCAN_SEEK_CNT_MAX(步进1)       减小  FMSCAN_SEEK_CNT_MAX(步进1)
*
*注意：不要插串口测试搜台数
*************************************************************/
#define FMSCAN_SEEK_CNT_MIN  5    //最小过零点数 5左右
#define FMSCAN_960_CNR       44  //谐波96M的基础cnr 30~40
#define FMSCAN_1080_CNR      44  //谐波108M的基础cnr 30~40
#define FMSCAN_AGC 			 -1  //AGC阈值  -55左右,默认最大增益
#define FMSCAN_ADD_DIFFER 	 -67 //低于此值增加noise differ, -67左右
#define FMSCAN_CNR           -3  //cnr  1以上
#define FMSCAN_P_DIFFER		 1   //power differ  1以上
#define FMSCAN_N_DIFFER   	 8   //noise differ  8左右
#define FM_IF                2   //0,1.875; 1,2.143; 2,1.5; 3,cnr低的中频听台


#define FMSCAN_SEEK_CNT_MAX  12   //FMSCAN_SEEK_CNT_MAX  若假台多，步进1减小此值。若想增加模糊台，步进1增大此值。
#define SEEK_CNT_ZERO_MAX   20   //SEEK_CNT_ZERO_MAX  若假台多，步进1减小此值。若想增加模糊台，步进1增大此值。


void fm_inside_init(void *priv);
bool fm_inside_set_fre(void *priv, u16 fre);
bool fm_inside_read_id(void *priv);
void fm_inside_powerdown(void *priv);
void fm_inside_mute(void *priv, u8 flag);

#endif
#endif // _FM_INSIDE_H_

