// Feed a local pair of synthetic tracks through Evergreen's own demuxer.
var media = new MediaSource();
var video = document.createElement('video');
video.style.cssText = 'position:absolute;left:0;top:0;width:50%;height:50%';
document.body.appendChild(video);
video.addEventListener('ended', function () {
    var report = new XMLHttpRequest();
    report.open('GET', '/ended');
    report.send();
});
media.addEventListener('sourceopen', function () {
    var pending = 2;
    function append(path, mime) {
        var buffer = media.addSourceBuffer(mime);
        var req = new XMLHttpRequest();
        req.open('GET', path);
        req.responseType = 'arraybuffer';
        req.onload = function () { buffer.appendBuffer(req.response); };
        buffer.addEventListener('updateend', function () {
            if (--pending === 0) {
                media.endOfStream();
                video.play();
            }
        });
        req.send();
    }
    if (pi3) append('/video.mp4', 'video/mp4; codecs="avc1.64001f"');
    else append('/video.webm', 'video/webm; codecs="vp9"');
    append('/audio.mp4', 'audio/mp4; codecs="mp4a.40.2"');
});
video.src = URL.createObjectURL(media);
video.addEventListener('error', function () {
    var report = new XMLHttpRequest();
    report.open('GET', '/failed');
    report.send();
});
