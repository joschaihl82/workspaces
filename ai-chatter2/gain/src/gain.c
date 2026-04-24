// Insert these includes near top of file
#include <alsa/asoundlib.h>
#include <stdio.h>

/*
 * setInputLoudness
 *   Sets microphone/capture controls that support dB to -60.00 dB (requested).
 *   Returns 0 if at least one control was successfully set, -1 on fatal error.
 */
int setInputLoudness(void) {
    const char *card = "default";
    const long requested_db = -6000; /* -60.00 dB in hundredths of dB */
    snd_mixer_t *handle = NULL;
    snd_mixer_elem_t *elem = NULL;
    snd_mixer_selem_id_t *sid = NULL;
    int err;
    int any_set = 0;

    if ((err = snd_mixer_open(&handle, 0)) < 0) {
        fprintf(stderr, "snd_mixer_open error: %s\n", snd_strerror(err));
        return -1;
    }

    if ((err = snd_mixer_attach(handle, card)) < 0) {
        fprintf(stderr, "snd_mixer_attach error: %s\n", snd_strerror(err));
        snd_mixer_close(handle);
        return -1;
    }

    if ((err = snd_mixer_selem_register(handle, NULL, NULL)) < 0) {
        fprintf(stderr, "snd_mixer_selem_register error: %s\n", snd_strerror(err));
        snd_mixer_close(handle);
        return -1;
    }

    if ((err = snd_mixer_load(handle)) < 0) {
        fprintf(stderr, "snd_mixer_load error: %s\n", snd_strerror(err));
        snd_mixer_close(handle);
        return -1;
    }

    /* Iterate all simple elements and try to set capture dB / raw volume where supported */
    for (elem = snd_mixer_first_elem(handle); elem; elem = snd_mixer_elem_next(elem)) {
        long min_db = 0, max_db = 0;
        long vol_min = 0, vol_max = 0;
        int changed = 0;

        /* Only consider simple elements */
        if (!snd_mixer_selem_is_active(elem))
            continue;

        /* Try to get capture dB range; if supported, set dB for common channels */
        if (snd_mixer_selem_get_capture_dB_range(elem, &min_db, &max_db) == 0) {
            long set_db = requested_db;
            if (set_db < min_db) set_db = min_db;
            if (set_db > max_db) set_db = max_db;

            snd_mixer_selem_channel_id_t channels[] = {
                SND_MIXER_SCHN_MONO,
                SND_MIXER_SCHN_FRONT_LEFT,
                SND_MIXER_SCHN_FRONT_RIGHT
            };

            for (size_t ci = 0; ci < sizeof(channels)/sizeof(channels[0]); ++ci) {
                snd_mixer_selem_channel_id_t ch = channels[ci];
                if (snd_mixer_selem_set_capture_dB(elem, ch, set_db, 0) == 0) {
                    changed = 1;
                }
            }
        }

        /* Also try to set raw capture volume if available (map linearly) */
        if (snd_mixer_selem_get_capture_volume_range(elem, &vol_min, &vol_max) == 0 && vol_max > vol_min) {
            /* If we have dB range, map requested_db into raw range using dB bounds if available */
            long raw_value = vol_min;
            if (snd_mixer_selem_get_capture_dB_range(elem, &min_db, &max_db) == 0 && max_db > min_db) {
                double ratio = (double)(requested_db - min_db) / (double)(max_db - min_db);
                if (ratio < 0.0) ratio = 0.0;
                if (ratio > 1.0) ratio = 1.0;
                raw_value = vol_min + (long)((vol_max - vol_min) * ratio + 0.5);
            } else {
                /* Fallback: set to 10% of raw range (approx 10% loudness) */
                raw_value = vol_min + (long)((vol_max - vol_min) * 0.10 + 0.5);
            }

            /* Set raw capture volume for all channels */
            if (snd_mixer_selem_set_capture_volume_all(elem, raw_value) == 0) {
                changed = 1;
            }
        }

        /* Try to enable capture switch if present */
        if (snd_mixer_selem_has_capture_switch(elem)) {
            if (snd_mixer_selem_set_capture_switch_all(elem, 1) == 0) {
                changed = 1;
            }
        }

        if (changed) {
            any_set = 1;
            if (snd_mixer_selem_id_malloc(&sid) == 0 && sid) {
                snd_mixer_selem_get_id(elem, sid);
                printf("Applied capture settings to element '%s'\n", snd_mixer_selem_id_get_name(sid));
                snd_mixer_selem_id_free(sid);
                sid = NULL;
            } else {
                printf("Applied capture settings to an element\n");
            }
        }
    }

    snd_mixer_close(handle);

    if (!any_set) {
        fprintf(stderr, "No capture element with dB/volume support was found or nothing changed.\n");
        return -1;
    }

    return 0;
}

int main() {
	setInputLoudness();
	return 0;
}
