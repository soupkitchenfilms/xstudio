# SPDX-License-Identifier: Apache-2.0
from xstudio.core import UuidActor, Uuid, actor, FrameRange, FrameRateDuration, FrameRate, FrameList, URI

import os
import re
from pathlib import Path
from urllib.parse import quote, unquote, urlsplit

import opentimelineio
from opentimelineio.schema import Track, Stack, Clip, Gap, ImageSequenceReference

def _resolved_url(target, directory):
    parts = urlsplit(target)
    if parts.scheme == "file" and not parts.netloc and not parts.path.startswith("/"):
        target = parts.path
    elif parts.scheme:
        return target
    # abspath, not resolve: path-prefix hooks must see the path as written.
    return Path(os.path.abspath(directory / unquote(target))).as_uri()


def _add_media(playlist, url, *args, **kwargs):
    # One missing or unreadable file must not stop the import.
    try:
        media = playlist.add_media(*args, **kwargs)
    except Exception as error:
        print("Skipping media {}: {}".format(url, error))
        return None
    if isinstance(media, list):
        print("Skipping media {}: {} items found".format(url, len(media)))
        return None
    return media


def _media_for(reference, playlist, timeline, lookup, directory):
    if isinstance(reference, ImageSequenceReference):
        if reference.rate <= 0 or reference.frame_step <= 0:
            raise ValueError("Image sequence rate and frame step must be positive")
        padding = max(1, reference.frame_zero_padding)
        symbol = "{:0%dd}" % padding
        if reference.start_frame < 0:
            # The sign is outside OTIO's padded magnitude.
            symbol = "{1}{2:0%dd}" % padding
        target = reference.abstract_target_url(quote(symbol))
        url = _resolved_url(target, directory)
        frames = None
        if reference.available_range is not None:
            count = reference.number_of_images_in_sequence()
            if count <= 0:
                return None
            last_time = reference.presentation_time_for_image_number(count - 1)
            frames = (reference.start_frame, reference.frame_for_time(last_time), reference.frame_step)
        key = (url, frames, reference.rate)
        if key in lookup:
            return lookup[key]
        if frames is None:
            parts = urlsplit(url)
            if parts.scheme != "file":
                return None
            path = unquote(parts.path)
            if parts.netloc and parts.netloc != "localhost":
                path = "//" + parts.netloc + path
            pattern = Path(path)
            prefix, suffix = pattern.name.split(symbol, 1)
            match_number = re.compile(re.escape(prefix) + r"(-?[0-9]+)" + re.escape(suffix))
            numbers = []
            try:
                items = list(pattern.parent.iterdir())
            except OSError as error:
                print("Skipping media {}: {}".format(path, error))
                items = []
            for item in items:
                match = match_number.fullmatch(item.name)
                if match and item.is_file():
                    number = int(match[1])
                    digits = str(abs(number)).zfill(padding)
                    if (match[1] == ("-" if number < 0 else "") + digits
                            and number >= reference.start_frame
                            and (number - reference.start_frame) % reference.frame_step == 0):
                        numbers.append(number)
            if not numbers:
                return None
            frame_list = FrameList(",".join(map(str, sorted(numbers))))
        else:
            frame_list = FrameList(*frames)
        media = _add_media(playlist, url, URI(url), frame_list, rate=FrameRate(reference.rate))
    else:
        target = getattr(reference, "target_url", None)
        if not target:
            return None
        key = _resolved_url(target, directory)
        if key in lookup:
            return lookup[key]
        media = _add_media(playlist, key, URI(key))
    if media is None:
        lookup[key] = None
        return None
    timeline.add_media(media)
    lookup[key] = media
    return media


def _sequence_range(reference, selection):
    rate = reference.rate
    available = reference.available_range
    start = reference.start_frame + (
        selection.start_time.rescaled_to(rate) - available.start_time.rescaled_to(rate)
    ).value
    return FrameRange(
        FrameRateDuration(int(start), FrameRate(rate)),
        FrameRateDuration(int(selection.duration.rescaled_to(rate).value), FrameRate(rate))
    )


def __process_obj(playlist, timeline, parent, obj, media_lookup, directory):
    for i in obj:
        if isinstance(i, Track):
            if i.kind == Track.Kind.Video:
                # print("Video Track")
                trk = timeline.create_video_track(i.name)
                if i.source_range is not None:
                    trk.active_range = FrameRange(FrameRateDuration(int(i.source_range.duration.value), FrameRate(i.source_range.duration.rate)))
                parent.insert_child(trk)
                __process_obj(playlist, timeline, trk, i.find_children(shallow_search=True), media_lookup, directory)

            elif i.kind == Track.Kind.Audio:
                # print("Audio Track")
                trk = timeline.create_audio_track(i.name)
                if i.source_range is not None:
                    trk.active_range = FrameRange(FrameRateDuration(int(i.source_range.duration.value), FrameRate(i.source_range.duration.rate)))
                parent.insert_child(trk)
                __process_obj(playlist, timeline, trk, i.find_children(shallow_search=True), media_lookup, directory)

        elif isinstance(i, Gap):
            # print("Gap")
            gap = timeline.create_gap(i.name)
            if i.source_range is not None:
                gap.active_range = FrameRange(FrameRateDuration(int(i.source_range.duration.value), FrameRate(i.source_range.duration.rate)))

            parent.insert_child(gap)

        elif isinstance(i, Clip):
            media = _media_for(i.media_reference, playlist, timeline, media_lookup, directory)
            if media is not None:
                clp = timeline.create_clip(media.uuid_actor(), i.name)
                avail = i.media_reference.available_range
                if isinstance(i.media_reference, ImageSequenceReference) and avail is not None:
                    clp.available_range = _sequence_range(i.media_reference, avail)
                    clp.active_range = _sequence_range(i.media_reference, i.source_range or avail)
                    parent.insert_child(clp)
                    continue
                if avail is not None:
                    clp.available_range = FrameRange(
                        FrameRateDuration(int(avail.start_time.value), FrameRate(avail.start_time.rate)),
                        FrameRateDuration(int(avail.duration.value), FrameRate(avail.duration.rate))
                    )
            else:
                clp = timeline.create_clip(UuidActor(Uuid(),actor()), i.name)

            if i.source_range is not None:
                clp.active_range = FrameRange(
                    FrameRateDuration(int(i.source_range.start_time.value), FrameRate(i.source_range.start_time.rate)),
                    FrameRateDuration(int(i.source_range.duration.value), FrameRate(i.source_range.duration.rate))
                )

            parent.insert_child(clp)

        elif isinstance(i, Stack):
            # print("Stack")
            stk = timeline.create_stack(i.name)
            if i.source_range is not None:
                stk.active_range = FrameRange(FrameRateDuration(int(i.source_range.duration.value), FrameRate(i.source_range.duration.rate)))
            parent.insert_child(stk)
            __process_obj(playlist, timeline, stk, i.find_children(shallow_search=True), media_lookup, directory)

def import_timeline(playlist, otio, name=None, before=Uuid(), directory=None):
    """Create Timeline from otio.

    Args:
        playlist(Playlist): Playlist object
        otio(OTIO Timeline): Otio timeline

    Kwargs:
        name(str): name of timeline.

    Returns:
        timeline(Uuid,Timeline): Returns container Uuid and Timeline.
    """
    if name is None:
        name = otio.name

    directory = Path(directory) if directory is not None else Path.cwd()
    print("Loading timeline")

    result = playlist.create_timeline(name, before)
    timeline = result[1]
    history = timeline.history
    enabled = history.enabled
    try:
        history.enabled = False
        media_lookup = {}
        for clip in otio.find_clips():
            _media_for(clip.media_reference, playlist, timeline, media_lookup, directory)

        __process_obj(playlist, timeline, timeline.stack, reversed(otio.video_tracks()), media_lookup, directory)
        __process_obj(playlist, timeline, timeline.stack, otio.audio_tracks(), media_lookup, directory)
    finally:
        history.enabled = enabled
    print("Timeline loaded")

    return result

def import_timeline_from_file(playlist, path, name=None, before=Uuid(), adapter_name=None):
    """Create Timeline from otio file.

    Args:
        playlist(Playlist): Playlist object
        path(str): Path to otio timeline

    Kwargs:
        name(str): name of timeline.
        before(Uuid): playlist position to add timeline.
        adapter_name(str): Override otio adapter

    Returns:
        timeline(Uuid,Timeline): Returns container Uuid and Timeline.
    """
    otio = opentimelineio.adapters.read_from_file(
        path, adapter_name=adapter_name
    )

    return import_timeline(playlist, otio, name, before, Path(path).absolute().parent)

