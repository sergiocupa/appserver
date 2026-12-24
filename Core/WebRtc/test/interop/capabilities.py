"""Lista codecs de envio/recepção de áudio e vídeo do Chrome instalado."""

import json
from signaling import Browser, find_browser


def main():
    browser = find_browser(None)
    if not browser:
        return 77
    with Browser(browser, url="about:blank") as nav:
        print("Chrome", nav.version())
        value = nav.cdp.js("({videoSend: RTCRtpSender.getCapabilities('video').codecs, "
                           "videoRecv: RTCRtpReceiver.getCapabilities('video').codecs, "
                           "audioSend: RTCRtpSender.getCapabilities('audio').codecs, "
                           "audioRecv: RTCRtpReceiver.getCapabilities('audio').codecs})")
        print(json.dumps(value, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
