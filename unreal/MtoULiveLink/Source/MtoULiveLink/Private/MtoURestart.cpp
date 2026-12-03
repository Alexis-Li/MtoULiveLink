// Copyright (C) 2026 Alexis-Li
// SPDX-License-Identifier: GPL-3.0-only
// Licensed under the GPL with additional terms; see NOTICE.
#include "MtoULiveLinkSource.h"
#include "MtoULiveLinkBinding.h"
#include "Engine/World.h"
#include "Misc/ScopeLock.h"
#include "UObject/UObjectIterator.h"

namespace
{
bool IsPlacedEditorActor(const AMtoULiveLinkActor* Actor)
{
    return IsValid(Actor) && !Actor->IsTemplate() && Actor->GetWorld()
        && Actor->GetWorld()->WorldType == EWorldType::Editor;
}
}

bool FMtoULiveLinkSource::CaptureSubjectsOnGameThread(FMtoUDiagnosticRecord& OutReason)
{
    ProtectedSubjects.Reset();
    const auto Refuse = [&OutReason](const TCHAR* Code, const TCHAR* Message, const FString& Detail = FString())
    {
        OutReason.Code = Code;
        OutReason.RawMessage = Message;
        OutReason.RawDetails = Detail;
        return false;
    };
    for (const TCHAR* Id : {FMtoUObjectIds::Character, FMtoUObjectIds::Secondary})
    {
        const bool bPrimary = FCString::Strcmp(Id, FMtoUObjectIds::Character) == 0;
        const FMtoULinkagePairing* Pairing = LinkageSession.FindPairing(Id);
        AMtoULiveLinkActor* Actor = Pairing ? Pairing->Actor.Get() : nullptr;
        if (bPrimary && Pairing && !IsPlacedEditorActor(Actor))
        {
            return Refuse(TEXT("PAIRING_REQUIRED"),
                TEXT("Pair a placed Binding actor with the primary Maya object before connecting."),
                Pairing->BindingPath);
        }
        if (bPrimary && !Pairing)
        {
            TArray<FString> Names;
            for (TObjectIterator<AMtoULiveLinkActor> It; It; ++It)
            {
                if (IsPlacedEditorActor(*It))
                {
                    Actor = *It;
                    Names.Add(Actor->GetPathName());
                }
            }
            if (Names.IsEmpty())
            {
                return Refuse(TEXT("NO_BINDING_ACTOR"),
                    TEXT("Place an MtoU_LiveLink binding actor in the Editor world before connecting. PIE is not supported."));
            }
            if (Names.Num() > 1)
            {
                Names.Sort();
                return Refuse(TEXT("MULTIPLE_BINDING_ACTORS"),
                    TEXT("Pair the primary Maya object with its Binding actor when the Editor world contains several actors."),
                    FString::Printf(TEXT("Found %d actors:\n%s"), Names.Num(), *FString::Join(Names, TEXT("\n"))));
            }
        }
        if (IsPlacedEditorActor(Actor))
        {
            FProtectedSubject& Subject = ProtectedSubjects.AddDefaulted_GetRef();
            Subject.ObjectId = Id;
            Subject.Actor = Actor;
            Subject.Binding = Actor->GetBinding();
            Subject.World = Actor->GetWorld();
            Subject.PairingGeneration = Pairing ? Pairing->Generation : FString();
            Subject.InstanceId = FGuid::NewGuid().ToString(EGuidFormats::Digits);
        }
    }
    return true;
}

bool FMtoULiveLinkSource::ValidateSubjectsOnGameThread() const
{
    for (const FProtectedSubject& Subject : ProtectedSubjects)
    {
        const AMtoULiveLinkActor* Actor = Subject.Actor.Get();
        const FMtoULinkagePairing* Pairing = LinkageSession.FindPairing(Subject.ObjectId);
        if (!IsPlacedEditorActor(Actor) || !Subject.World.IsValid() || Actor->GetWorld() != Subject.World.Get()
            || TWeakObjectPtr<UMtoULiveLinkBinding>(Actor->GetBinding()) != Subject.Binding
            || (Pairing ? Pairing->Generation : FString()) != Subject.PairingGeneration
            || (Pairing && Pairing->Actor.Get() != Actor))
        {
            return false;
        }
    }
    return !ProtectedSubjects.IsEmpty();
}

void FMtoULiveLinkSource::StopRestart(const FString& Code, const FString& Detail)
{
    FScopeLock Lock(&RestartMutex);
    const bool bWasActive = Restart.IsActive();
    Restart.Stop(Code, Detail);
    if (bWasActive)
    {
        RecordSessionEnd({Restart.ActiveSession, Restart.Code, Restart.Detail, {},
            EMtoUDiagnosticSeverity::Error, TEXT("Disconnect")});
    }
    bRestartStatusDirty = true;
}

bool FMtoULiveLinkSource::ExpireRestartLocked()
{
    if (!Restart.Expire(RestartNow()))
    {
        return false;
    }
    RecordSessionEnd({Restart.ActiveSession, Restart.Code, Restart.Detail, {},
        EMtoUDiagnosticSeverity::Error, TEXT("Disconnect")});
    bRestartStatusDirty = true;
    return true;
}

void FMtoULiveLinkSource::ReflectRestartOnGameThread()
{
    FMtoURestartOperation Copy;
    {
        FScopeLock Lock(&RestartMutex);
        if (!bRestartStatusDirty) { return; }
        bRestartStatusDirty = false;
        Copy = Restart;
    }
    if (Copy.Phase == FMtoURestartOperation::EPhase::Ready && Copy.ActiveSession == GameThreadSession)
    {
        SetStatus(TEXT("Connected to Maya"));
        for (const FMtoUSessionObject& Object : SessionObjects)
        {
            if (AMtoULiveLinkActor* Actor = Object.Actor.Get())
            {
                const FMtoUDiagnosticRecord& Warning = Object.NegotiationWarning;
                const FString Detail = Warning.RawDetails.IsEmpty()
                    ? Warning.RawMessage : Warning.RawMessage + TEXT("\n") + Warning.RawDetails;
                Actor->SetConnectionState(Object.NegotiatedState, Detail, Warning.Code);
                Actor->NoteSessionStreaming();
            }
        }
        return;
    }
    const bool bStopped = Copy.Phase == FMtoURestartOperation::EPhase::Stopped;
    const FMtoUDiagnosticRecord EndReason = bStopped
        ? GetSessionEndReason(Copy.ActiveSession) : FMtoUDiagnosticRecord();
    FString Detail = bStopped ? Copy.Code + TEXT(": ") + Copy.Detail
        : TEXT("Reconnecting after inputs changed...");
    const FString Residual = LinkageSession.GetView().RecoveryResidual;
    if (!Residual.IsEmpty() && !Detail.Contains(Residual))
    { Detail += TEXT("\nRecovery residual: ") + Residual; }
    SetStatus(Detail);
    for (const FProtectedSubject& Subject : ProtectedSubjects)
    {
        if (AMtoULiveLinkActor* Actor = Subject.Actor.Get())
        {
            Actor->SetConnectionState(bStopped
                ? (Copy.Code == TEXT("RESTART_CANCELLED") ? EMtoUConnectionState::Disconnected : EMtoUConnectionState::Error)
                : EMtoUConnectionState::Reconnecting, Detail,
                bStopped && EndReason.Code.IsEmpty() ? Copy.Code : EndReason.Code);
        }
    }
}

void FMtoULiveLinkSource::TickRestartOnGameThread()
{
    uint64 Cleanup = 0;
    {
        FScopeLock Lock(&RestartMutex);
        if (Restart.bNeedsCleanup)
        {
            Cleanup = Restart.OldSession;
            Restart.bNeedsCleanup = false;
        }
    }
    if (Cleanup)
    {
        // Finish restoring the old stream before granting a new transport.
        // Timeout does not waive this cleanup, even if the worker closed it.
        EndStreamingSessionOnGameThread(Cleanup);
        const FString Residual = LinkageSession.GetView().RecoveryResidual;
        FScopeLock Lock(&RestartMutex);
        if (Restart.OldSession == Cleanup)
        {
            if (!Residual.IsEmpty())
            {
                Restart.Stop(TEXT("RECOVERY_REFUSED"), Residual);
                RecordSessionEnd({Restart.ActiveSession, TEXT("RECOVERY_REFUSED"),
                    TEXT("The original linkage writers could not be restored."), Residual,
                    EMtoUDiagnosticSeverity::Error, TEXT("Linkage")});
            }
            else { Restart.bRecovered = true; }
            bRestartStatusDirty = true;
        }
    }
    bool bActive = false;
    {
        FScopeLock Lock(&RestartMutex);
        bActive = Restart.IsActive();
    }
    if (bActive && !ValidateSubjectsOnGameThread())
    {
        StopRestart(TEXT("SUBJECT_CHANGED"), TEXT("The World, Actor, Binding or pairing instance changed."));
    }
    {
        FScopeLock Lock(&RestartMutex);
        ExpireRestartLocked();
        if (Restart.Phase == FMtoURestartOperation::EPhase::Ending
            && Restart.bRecovered && Restart.PreparedRevision > 0
            && (Restart.SourceRevision == 0 || Restart.SourceRevision == Restart.PreparedRevision))
        {
            Restart.Token = FGuid::NewGuid().ToString(EGuidFormats::Digits);
            Restart.Phase = FMtoURestartOperation::EPhase::Permitted;
            Restart.bStatePending = true;
            bRestartStatusDirty = true;
        }
    }
    ReflectRestartOnGameThread();
}

bool FMtoULiveLinkSource::IsRestartBlocked(uint64 SessionId)
{
    FScopeLock Lock(&RestartMutex);
    ExpireRestartLocked();
    return Restart.ActiveSession == SessionId
        && (Restart.Phase == FMtoURestartOperation::EPhase::Stopped
            || Restart.Phase == FMtoURestartOperation::EPhase::Ending);
}
