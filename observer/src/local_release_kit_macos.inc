fs::path download_release_kit(const Json& selected,const fs::path& stage,const ReleaseUpdateProgressSink& sink) {
    const auto archive=stage/selected.at("archive_name").get<std::string>();
    report_update(sink,{ReleaseUpdateStep::downloading,0,selected.at("bytes").get<std::uint64_t>()});
    fetch(selected.at("archive_url"),128U*1024*1024,archive,sink,selected.at("bytes").get<std::uint64_t>());
    report_update(sink,{ReleaseUpdateStep::verifying_archive});
    const auto hash=digest(read_text(archive,128U*1024*1024,true));
    const auto checksum=fetch(selected.at("checksum_url"),512);
    const auto expected=hash+"  "+selected.at("archive_name").get<std::string>();
    require(fs::file_size(archive)==selected.at("bytes").get<std::uint64_t>() && hash==selected.at("sha256").get<std::string>() && (checksum==expected || checksum==expected+"\n"),"update-checksum-mismatch","The downloaded archive did not match the offered SHA-256. Installation was not started.");
    std::string listing;run("/usr/bin/tar",{"-tf",archive.string()},15,&listing);verify_release_listing(listing,selected.at("version"));
    report_update(sink,{ReleaseUpdateStep::extracting});
    ensure_private_directory(stage/"unpacked",true);
    std::string extracted;run("/usr/bin/tar",{"-xf",archive.string(),"-C",(stage/"unpacked").string()},30,&extracted);
    const auto kit=stage/"unpacked"/("shin-local-"+selected.at("version").get<std::string>()+"-macos-arm64");
    report_update(sink,{ReleaseUpdateStep::verifying_kit});
    const auto checked=verify_local_kit(kit);
    require(checked.at("version")==selected.at("version"),"update-release-invalid","The kit version differs from the offered release.");
    return kit;
}
