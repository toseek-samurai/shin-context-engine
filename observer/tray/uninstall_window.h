- (void)closeRemovalReview {
    release_project_operation();
    if (!self.item) [NSApp terminate:nil];
}

- (NSWindow*)showRemovalProgress:(const char*)message {
    NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 440, 112)
        styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
    window.title = ui_text("Remove Shin");
    NSTextField* label = live_label(message);
    label.frame = NSMakeRect(56, 42, 364, 30);
    label.font = [NSFont systemFontOfSize:15 weight:NSFontWeightMedium];
    NSProgressIndicator* progress = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(22, 45, 24, 24)];
    progress.style = NSProgressIndicatorStyleSpinning;
    [progress startAnimation:nil];
    [window.contentView addSubview:label];
    [window.contentView addSubview:progress];
    [window center];
    [NSApp activateIgnoringOtherApps:YES];
    [window makeKeyAndOrderFront:nil];
    return window;
}

- (NSScrollView*)removalDetails:(const Json&)review {
    const bool full = review.value("full", false);
    NSMutableString* text = [NSMutableString stringWithFormat:@"%@\n%s\n\n", ui_text("Shin Monitor, CLI and background service"),
        review.at("prefix").get_ref<const std::string&>().c_str()];
    const auto& links = review.at("command_links");
    if (!links.empty()) {
        [text appendFormat:@"%@\n", ui_text("Command links to remove")];
        for (const auto& link : links) [text appendFormat:@"%s\n", link.get_ref<const std::string&>().c_str()];
        [text appendString:@"\n"];
    }
    const auto data_path = review.at("data_path").get<std::string>();
    if (!data_path.empty())
        [text appendFormat:@"%@\n%s\n\n", ui_text(full ? "Shin project registrations, indexes, history and settings to erase" :
            "Local data and MCP settings to keep"), data_path.c_str()];
    if (full) {
        [text appendFormat:@"%@\n\n%@\n", ui_text("Shin Monitor preferences"), ui_text("Shin MCP entries to remove")];
        const auto& clients = review.at("client_settings");
        if (clients.empty()) [text appendFormat:@"%@\n", ui_text("No verified Shin entries found.")];
        for (const auto& row : clients)
            [text appendFormat:@"%s\n%s\n", row.at("label").get_ref<const std::string&>().c_str(),
                row.at("path").get_ref<const std::string&>().c_str()];
        const auto& manual = review.at("manual_client_settings");
        if (!manual.empty()) {
            [text appendFormat:@"\n%@\n", ui_text("MCP settings files that need manual review and will be kept")];
            for (const auto& row : manual)
                [text appendFormat:@"%s\n", row.at("path").get_ref<const std::string&>().c_str()];
        }
    }
    NSScrollView* scroll = [NSTextView scrollableTextView];
    scroll.frame = NSMakeRect(0, 0, 460, 240);
    scroll.hasVerticalScroller = YES;
    NSTextView* detail = (NSTextView*)scroll.documentView;
    detail.string = text;
    detail.editable = NO;
    detail.font = [NSFont systemFontOfSize:13];
    detail.textContainerInset = NSMakeSize(8, 6);
    return scroll;
}

- (NSString*)removalError:(const Json&)result launchFailure:(NSString*)failure {
    if (failure.length) return failure;
    const auto code = cli_error_code(result);
    if (code == "uninstall-review-changed") return ui_text("The removal scope changed. Review the list again.");
    return diagnostic_text_content(result.value("error", Json::object()).value("message", code));
}

- (void)applyRemoval:(BOOL)full revision:(NSString*)revision {
    self.removingInstallation = YES;
    NSWindow* progress = [self showRemovalProgress:"Removing Shin…"];
    NSMutableArray<NSString*>* arguments = [@[@"--revision", revision] mutableCopy];
    if (full) [arguments addObject:@"--full"];
    [self runCLI:@"uninstall" arguments:arguments completion:^(Json result, NSString* failure) {
        self.removingInstallation = NO;
        [progress orderOut:nil];
        const bool removed = !failure && result.value("ok", false) && result.value("phase", "") == "removed";
        if (removed && full) {
            NSString* domain = NSBundle.mainBundle.bundleIdentifier;
            if (domain.length) [NSUserDefaults.standardUserDefaults removePersistentDomainForName:domain];
        }
        NSAlert* alert = [[NSAlert alloc] init];
        alert.messageText = ui_text(removed ? "Shin removed" : "Shin removal did not complete");
        if (removed) {
            const bool manual = !result.value("manual_client_settings", Json::array()).empty();
            alert.informativeText = ui_text(!full ? "Local Shin data and agent settings are still available." :
                manual ? "Local Shin data and verified MCP entries were removed. Review the settings files listed before removal." :
                "Local Shin data and verified MCP entries were removed.");
            [alert addButtonWithTitle:ui_text("Close")];
        } else {
            alert.informativeText = [self removalError:result launchFailure:failure];
            [alert addButtonWithTitle:ui_text("Close")];
            [alert addButtonWithTitle:ui_text("Review again")];
        }
        [NSApp activateIgnoringOtherApps:YES];
        const auto choice = [alert runModal];
        if (removed) [NSApp terminate:nil];
        else if (choice == NSAlertSecondButtonReturn) [self reviewRemoval:full];
        else [self closeRemovalReview];
    }];
}

- (void)reviewRemoval:(BOOL)full {
    NSWindow* progress = [self showRemovalProgress:"Reviewing the removal scope…"];
    [self runCLI:@"uninstall" arguments:(full ? @[@"--preview", @"--full"] : @[@"--preview"]) completion:^(Json review, NSString* failure) {
        [progress orderOut:nil];
        NSAlert* alert = [[NSAlert alloc] init];
        if (failure || !review.value("ok", false) || review.value("phase", "") != "review") {
            alert.messageText = ui_text("Could not review Shin removal");
            alert.informativeText = [self removalError:review launchFailure:failure];
            [NSApp activateIgnoringOtherApps:YES];
            [alert runModal];
            [self closeRemovalReview];
            return;
        }
        alert.messageText = ui_text(full ? "Remove Shin and erase its local data?" : "Remove the Shin kit?");
        alert.informativeText = ui_text(full ? "Review the folders and MCP entries below. Local Shin history and settings will be erased. Project source files stay in place." :
            "Review the kit and command links below. Your project source files, local Shin data and MCP settings stay in place.");
        alert.accessoryView = [self removalDetails:review];
        [alert addButtonWithTitle:ui_text("Cancel")].keyEquivalent = [NSString stringWithFormat:@"%C", (unichar)27];
        NSButton* remove = [alert addButtonWithTitle:ui_text(full ? "Remove and erase data" : "Remove kit")];
        remove.hasDestructiveAction = YES;
        remove.keyEquivalent = @"";
        [NSApp activateIgnoringOtherApps:YES];
        if ([alert runModal] == NSAlertSecondButtonReturn) {
            NSString* revision = [NSString stringWithUTF8String:review.at("revision").get_ref<const std::string&>().c_str()];
            [self applyRemoval:full revision:revision];
        } else [self closeRemovalReview];
    }];
}

- (void)showRemovalOptions:(id)sender {
    (void)sender;
    if (!self.installedApplication || shin::observer::homebrew_managed()) return;
    bool expected = false;
    if (!project_management_busy.compare_exchange_strong(expected, true)) return;
    [self closePanel:nil];
    try {
        if (const auto removal = pending_local_uninstall(current_executable_path())) {
            [self reviewRemoval:*removal];
            return;
        }
    } catch (const std::exception&) { /* The normal review checks the installation. */ }
    NSAlert* choice = [[NSAlert alloc] init];
    choice.messageText = ui_text("Remove Shin");
    choice.informativeText = ui_text("Choose whether to keep your local Shin data and agent settings. You can review the exact removal before confirming.");
    [choice addButtonWithTitle:ui_text("Cancel")].keyEquivalent = [NSString stringWithFormat:@"%C", (unichar)27];
    [choice addButtonWithTitle:ui_text("Review kit removal")].keyEquivalent = @"";
    [choice addButtonWithTitle:ui_text("Review full removal")].keyEquivalent = @"";
    [NSApp activateIgnoringOtherApps:YES];
    const auto answer = [choice runModal];
    if (answer == NSAlertSecondButtonReturn || answer == NSAlertThirdButtonReturn)
        [self reviewRemoval:answer == NSAlertThirdButtonReturn];
    else release_project_operation();
}
