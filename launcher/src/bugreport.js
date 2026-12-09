import { api, toast, errText } from './util.js';
import { t } from './i18n.js';

/** Makes the bug-report zip (src-tauri/src/diag.rs), which the launcher then shows in the file manager. */
export async function makeBugReport() {
  try {
    const r = await api('make_bug_report');
    toast(t('about.report.made', { path: r.path }), 'ok');
  } catch (e) {
    toast(errText(e), 'error');
  }
}
