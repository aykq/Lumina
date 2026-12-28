param([string]$Source, [string]$Out)
$text = [IO.File]::ReadAllText($Source)
$names = 'ReadFileBytes','PremultiplyBGRA','SwapRB','SwapRBAndPremultiply','ForBands','FinishPixels','OrientRows','OrientPixels','DecodeJpegPixels','WicQueryStr','WicQueryStr2','WicQueryRational','WicQueryRational2',
    'WicReadGPSCoord','WicQueryGPSAltitude','ExifOrientationToTransform','WicReadOrientation',
    'ResolveDecodeThreads','ReadPngExif','WicReadIccProfile','WicReadFrameMeta','DecodeWithWIC','WicQueryUInt','BoxShrink','DecodeAnimatedGif','ExtractMetaWIC','UnpremultiplyInPlace','WriteAllBytes','PatchExifOrientation','PatchExifPixelInfo','JpegPatchPixelInfo',
    'ReadBE32','NormalizeExifTiff','ExifFromTiffFile','ExtractExifTiff','JpegHasExif','JpegInsertExif','Crc32',
    'PngInsertExif','RewriteFileBytes','ApplyExifToWicFrame','WriteGifPixels','SaveImageWIC','DecodeImage',
    'CanJxlCarryJpeg','DetectJpegRepack','JpegStripIcc','EncodeToFile','ReplaceWithTemp','CanOverwriteImage','SaveImage'
$parts = foreach ($n in $names) {
    $m = [regex]::Matches($text, "(?m)^(static )?[\w:<>]+[ \*]+$n\([^;{]*\)\s*\{")
    if ($m.Count -ne 1) { throw "expected one definition of $n, found $($m.Count)" }
    $i = $m[0].Index + $m[0].Length
    $depth = 1
    while ($depth -gt 0) {
        if ($text[$i] -eq '{') { $depth++ } elseif ($text[$i] -eq '}') { $depth-- }
        $i++
    }
    [pscustomobject]@{ At = $m[0].Index; Code = $text.Substring($m[0].Index, $i - $m[0].Index) }
}
[IO.File]::WriteAllText($Out, (($parts | Sort-Object At).Code -join "`n`n"), [Text.UTF8Encoding]::new($false))
