/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "config.h"

#include "nm-openfortivpn-service-defines.h"
#include "password-choice.h"

gboolean
nm_openfortivpn_apply_password_choice(NMSettingVpn *s_vpn,
                                      gboolean      save,
                                      const char   *password)
{
    NMSettingSecretFlags flags = NM_SETTING_SECRET_FLAG_NONE;
    nm_setting_get_secret_flags(NM_SETTING(s_vpn), NM_OPENFORTIVPN_KEY_PASSWORD, &flags, NULL);

    if (save) {
        if (!password || !*password)
            return FALSE;
        nm_setting_set_secret_flags(NM_SETTING(s_vpn), NM_OPENFORTIVPN_KEY_PASSWORD,
                                    NM_SETTING_SECRET_FLAG_AGENT_OWNED, NULL);
        nm_setting_vpn_add_secret(s_vpn, NM_OPENFORTIVPN_KEY_PASSWORD, password);
        return TRUE;
    }

    if (flags & NM_SETTING_SECRET_FLAG_NOT_SAVED)
        return FALSE;

    nm_setting_set_secret_flags(NM_SETTING(s_vpn), NM_OPENFORTIVPN_KEY_PASSWORD,
                                NM_SETTING_SECRET_FLAG_NOT_SAVED, NULL);
    nm_setting_vpn_remove_secret(s_vpn, NM_OPENFORTIVPN_KEY_PASSWORD);
    return TRUE;
}
