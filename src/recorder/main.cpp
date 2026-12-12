#include "media.h"

void recorder_media_close(recorder_media *media)
{
    // A failed submit/return can leave MPP reading a capture slot. Never QBUF
    // from a destructor. Stop the encoder before releasing the capture pool.
    encoder_close(&media->codec);
    capture_close(&media->capture);
    detector_close(&media->detection);
}

namespace {
class MediaOwner {
public:
    recorder_media state{};
    MediaOwner() { state.capture.fd=-1; }
    MediaOwner(const MediaOwner&) = delete;
    MediaOwner& operator=(const MediaOwner&) = delete;
    ~MediaOwner() { recorder_media_close(&state); }
};
}

int main(int argc,char **argv)
{
    MediaOwner owner;
    return recorder_run(argc,argv,&owner.state);
}
