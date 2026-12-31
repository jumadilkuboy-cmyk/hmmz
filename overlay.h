/* API bersama scheduler (C) dan overlay (C++17) */
#ifndef CHUNKSCHED_OVERLAY_H
#define CHUNKSCHED_OVERLAY_H

#ifdef __cplusplus
extern "C" {
#endif

enum { CS_MODE_LOG, CS_MODE_APPLY, CS_MODE_ADAPTIVE };
enum { CS_BALANCED, CS_ELYTRA, CS_SHADER, CS_HEMAT, CS_NPRESET };
enum { CS_NICE, CS_HIGH, CS_LOW, CS_INTERVAL, CS_IDLE, CS_HOLD, CS_SPIKE, CS_IO, CS_NKEY };

typedef struct {
  int mode;
  int preset;     /* preset dasar; nilai di v[] boleh menimpanya */
  int v[CS_NKEY];
} CsSettings;

typedef struct {
  int ready;      /* 0 sampai worker selesai membaca config */
  int engaged, fallback, lowered;
  double load;    /* CPU proses, persen satu core */
} CsStatus;

/* thread-safe, boleh dipanggil dari thread mana pun */
void cs_snapshot(CsSettings *set, CsStatus *st);
void cs_submit(const CsSettings *set);   /* diterapkan dan disimpan oleh worker */
void cs_preset_fill(CsSettings *set, int preset);
int cs_preset_match(const CsSettings *set); /* -1 = custom */
void cs_log(const char *msg);

int overlay_start(void);
void overlay_stop(void);

#ifdef __cplusplus
}
#endif
#endif
