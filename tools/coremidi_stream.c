/* CoreMIDI byte stream for the hardware soak tool. MIT license. */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void receive(const MIDIPacketList *packets, void *context, void *source)
{
    (void)context;
    (void)source;
    const MIDIPacket *packet = &packets->packet[0];
    for (UInt32 i = 0; i < packets->numPackets; ++i) {
        size_t offset = 0;
        while (offset < packet->length) {
            ssize_t n = write(STDOUT_FILENO, packet->data + offset,
                              packet->length - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return;
            offset += (size_t)n;
        }
        packet = MIDIPacketNext(packet);
    }
}

static void endpoint_name(MIDIEndpointRef endpoint, char *name, size_t capacity)
{
    CFStringRef value = NULL;
    name[0] = '\0';
    if (MIDIObjectGetStringProperty(endpoint, kMIDIPropertyDisplayName, &value) != noErr)
        MIDIObjectGetStringProperty(endpoint, kMIDIPropertyName, &value);
    if (value != NULL) {
        CFStringGetCString(value, name, (CFIndex)capacity, kCFStringEncodingUTF8);
        CFRelease(value);
    }
}

static int matches(const char *name, const char *filter)
{
    if (strcmp(filter, "auto") != 0) return strcasestr(name, filter) != NULL;
    return strcasestr(name, "Play") != NULL || strcasestr(name, "Moth") != NULL;
}

int main(int argc, char **argv)
{
    const char *filter = argc > 1 ? argv[1] : "auto";
    const int listing = strcmp(filter, "--list") == 0;
    MIDIEndpointRef source = 0, destination = 0;
    char name[256];
    for (ItemCount i = 0; i < MIDIGetNumberOfSources(); ++i) {
        MIDIEndpointRef endpoint = MIDIGetSource(i);
        endpoint_name(endpoint, name, sizeof name);
        if (listing) fprintf(stderr, "source %s\n", name);
        if (!source && matches(name, filter)) source = endpoint;
    }
    for (ItemCount i = 0; i < MIDIGetNumberOfDestinations(); ++i) {
        MIDIEndpointRef endpoint = MIDIGetDestination(i);
        endpoint_name(endpoint, name, sizeof name);
        if (listing) fprintf(stderr, "destination %s\n", name);
        if (!destination && matches(name, filter)) destination = endpoint;
    }
    if (listing) return 0;
    if (!source || !destination) {
        fprintf(stderr, "CoreMIDI source and destination matching '%s' are required; run --list\n", filter);
        return 1;
    }

    MIDIClientRef client = 0;
    MIDIPortRef input = 0, output = 0;
    if (MIDIClientCreate(CFSTR("Moth HIL"), NULL, NULL, &client) != noErr ||
        MIDIInputPortCreate(client, CFSTR("Moth HIL input"), receive, NULL, &input) != noErr ||
        MIDIOutputPortCreate(client, CFSTR("Moth HIL output"), &output) != noErr ||
        MIDIPortConnectSource(input, source, NULL) != noErr) {
        fprintf(stderr, "CoreMIDI port setup failed\n");
        return 1;
    }
    unsigned char bytes[1024];
    for (;;) {
        ssize_t count = read(STDIN_FILENO, bytes, sizeof bytes);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        MIDIPacketList packets;
        MIDIPacket *packet = MIDIPacketListInit(&packets);
        if (!MIDIPacketListAdd(&packets, sizeof packets, packet, 0,
                               (UInt16)count, bytes) ||
            MIDISend(output, destination, &packets) != noErr) {
            fprintf(stderr, "CoreMIDI send failed\n");
            return 1;
        }
    }
    MIDIPortDisconnectSource(input, source);
    MIDIPortDispose(input);
    MIDIPortDispose(output);
    MIDIClientDispose(client);
    return 0;
}
