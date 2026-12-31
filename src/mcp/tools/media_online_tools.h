/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the Fase 17 online-media tools: `media_search` and
 *  `media_download`.
 *
 *  `media_search` (provider, kind, query, page) searches one official
 *  provider API with the user's own BYOK key (Pexels/Pixabay/
 *  Openverse/Shutterstock; Google/Bing/Yahoo are refused with the
 *  a05-a07 rationale, Yahoo also returns a manual browser URL) and
 *  returns thumbnail/source/license/author per item plus the a09
 *  license assessment. It never returns a downloadable URL: each
 *  item carries an opaque `result_id` bound server-side to the exact
 *  search result, so a client cannot substitute an arbitrary URL or
 *  a forged license at download time. Result ids expire after
 *  30 minutes and die with the server process.
 *
 *  `media_download` (result_id, dest_dir, variant_index?,
 *  file_name?, dry_run?, confirm_token?, shutterstock_subscription_id?,
 *  shutterstock_size?, license_type?) is a mutation: dest_dir must be
 *  inside the write allowed roots, Deny assessments are refused,
 *  AllowWithConfirmation and Shutterstock licensing (which consumes
 *  the user's subscription) need the confirm_token flow bound to the
 *  exact arguments and to the a09 confirmation text. The download
 *  runs as a `jobs` job through the a08 safe downloader (license
 *  first, SSRF guard, caps, sniff); on success the file is imported
 *  into the bin as one undo step and stamped with the a16
 *  `kdenlive:credit` producer property. Poll `jobs` for progress,
 *  the imported bin id and the credit record.
 *
 *  API keys are resolved server-side (ProviderKeys) and are never
 *  accepted as tool arguments, returned, or logged. Handlers run on
 *  the main thread; search waits with a bounded event loop like
 *  bin_import's loading wait.
 */
void registerOnlineMediaTools(ToolRegistry &registry);

} // namespace Mcp
