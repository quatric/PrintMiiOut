// Hands a finished model to Prusa EasyPrint or a desktop slicer.
//
// Slicer links need an address to fetch the model from, and the model only
// exists in this browser. Prusa's import API takes the file and gives back a
// temporary public address (about 30 minutes), which every link below uses.
// https://slicer.printables.com/developers/import

const IMPORT_URL = 'https://slicer.printables.com/import';
const TEMP_PREFIX = 'https://slicer.printables.com/import/temp/';
const MAX_BYTES = 100_000_000;

export async function uploadModel(blob, name) {
  if (blob.size > MAX_BYTES) throw new Error('This model is over the 100 MB limit, so download it instead.');
  const form = new FormData();
  form.append('file', blob, name);
  form.append('file_name', name);
  form.append('file_source_name', 'PrintMiiOut');
  form.append('file_source_url', 'https://printmiiout.com/');
  let response;
  try {
    const signal = typeof AbortSignal !== 'undefined' && typeof AbortSignal.timeout === 'function'
      ? AbortSignal.timeout(30000) : undefined;
    response = await fetch(IMPORT_URL, {
      method: 'POST',
      headers: { Accept: 'application/json' },
      credentials: 'omit',
      body: form,
      signal,
    });
  } catch {
    throw new Error('Could not reach EasyPrint. Check your connection, or download the file instead.');
  }
  const data = response.ok ? await response.json().catch(() => null) : null;
  const url = data && data.file_url;
  if (typeof url !== 'string' || !url.startsWith(TEMP_PREFIX)) {
    throw new Error('EasyPrint did not take the file. Try again, or download it instead.');
  }
  return url;
}

export function printLinks(fileUrl, name, { userAgent = navigator.userAgent, touchPoints = navigator.maxTouchPoints } = {}) {
  const file = encodeURIComponent(fileUrl);
  const easyPrint = new URL('https://www.printables.com/slice');
  easyPrint.search = new URLSearchParams({
    file_url: fileUrl,
    file_name: name,
    file_source_name: 'PrintMiiOut',
    file_source_url: 'https://printmiiout.com/',
  });
  const links = [{ label: 'Prusa EasyPrint', href: easyPrint.href, newTab: true }];
  // The slicers are desktop programs. An iPad calls itself a Mac, but has touch.
  const mac = /Macintosh/.test(userAgent);
  if (/Android|iPhone|iPad|iPod|Mobile/i.test(userAgent) || (mac && touchPoints > 1)) return links;
  links.push(
    { label: 'PrusaSlicer', href: `prusaslicer://open?file=${file}` },
    { label: 'OrcaSlicer', href: `orcaslicer://open?file=${file}` },
    // Bambu Studio on a Mac registers a scheme of its own.
    { label: 'Bambu Studio', href: mac ? `bambustudioopen://${file}` : `bambustudio://open?file=${file}` },
  );
  return links;
}
